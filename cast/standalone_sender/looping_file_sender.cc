// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/standalone_sender/looping_file_sender.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <span>
#include <utility>

#if defined(CAST_STANDALONE_SENDER_HAVE_PERFORMANCE_OVERLAY)
#include "cast/standalone_sender/performance_metrics_overlay.h"
#endif
#if defined(CAST_STANDALONE_SENDER_HAVE_LIBAOM)
#include "cast/standalone_sender/streaming_av1_encoder.h"
#endif
#if defined(CAST_STANDALONE_SENDER_HAVE_FFMPEG)
#include "cast/standalone_sender/streaming_ffmpeg_encoder.h"
#endif
#include "cast/standalone_sender/streaming_vpx_encoder.h"
#include "cast/streaming/rtp_time.h"
#include "platform/base/trivial_clock_traits.h"
#include "util/osp_logging.h"
#include "util/trace_logging.h"

namespace openscreen::cast {

namespace {

// Wraps all rows of `frame` plane `index` in one span, then narrows it to the
// visible `width` x `height` rectangle, from its first pixel to its last one.
Plane GetVisiblePlane(const AVFrame& frame, int index, int width, int height) {
  // The chroma planes (1 and 2) are subsampled by two in both dimensions.
  const int shift = index == 0 ? 0 : 1;
  const int stride = frame.linesize[index];
  OSP_CHECK_GT(stride, 0);
  const size_t plane_rows = (frame.height + shift) >> shift;
  const std::span<uint8_t> plane(frame.data[index], stride * plane_rows);

  const size_t offset =
      stride * (frame.crop_top >> shift) + (frame.crop_left >> shift);
  const size_t visible_width = (width + shift) >> shift;
  const size_t visible_rows = (height + shift) >> shift;
  return Plane{
      plane.subspan(offset, stride * (visible_rows - 1) + visible_width),
      stride};
}

}  // namespace

// If `source` is larger than `target`, scales it down to fit while keeping the
// same aspect ratio. If `source` already fits, returns `source` as is.
Resolution GetMaybeDownscaledResolution(Resolution source, Resolution target) {
  // Do not upscale if the source already fits inside the target box.
  if (target.IsSupersetOf(source)) {
    return source;
  }

  // Use the smaller scale factor on both sides to keep the aspect ratio.
  const double scale =
      std::min(static_cast<double>(target.width) / source.width,
               static_cast<double>(target.height) / source.height);

  // Round to the nearest pixel, keep at least 2 pixels, and make the size even
  // (`& ~1`) because YUV420P requires even width and height.
  const int width =
      std::max(2, static_cast<int>(std::round(source.width * scale))) & ~1;
  const int height =
      std::max(2, static_cast<int>(std::round(source.height * scale))) & ~1;
  return {width, height};
}

YuvPlanes GetVisiblePlanes(const AVFrame& frame) {
  OSP_CHECK_EQ(frame.format, AV_PIX_FMT_YUV420P);
  const int width = frame.width - frame.crop_left - frame.crop_right;
  const int height = frame.height - frame.crop_top - frame.crop_bottom;
  OSP_CHECK_GT(width, 0);
  OSP_CHECK_GT(height, 0);

  return YuvPlanes{.width = width,
                   .height = height,
                   .y = GetVisiblePlane(frame, 0, width, height),
                   .u = GetVisiblePlane(frame, 1, width, height),
                   .v = GetVisiblePlane(frame, 2, width, height)};
}

LoopingFileSender::LoopingFileSender(
    Environment& environment,
    ConnectionSettings settings,
    const SenderSession* session,
    SenderSession::ConfiguredSenders senders,
    ShutdownCallback shutdown_callback,
    std::unique_ptr<StreamingVideoEncoder> video_encoder)
    : env_(environment),
      settings_(std::move(settings)),
      session_(session),
      shutdown_callback_(std::move(shutdown_callback)),
      video_encoder_(video_encoder ? std::move(video_encoder)
                                   : CreateVideoEncoder(
                                         StreamingVideoEncoder::Parameters{
                                             .codec = settings.codec},
                                         env_.task_runner(),
                                         std::move(senders.video_sender))),
      next_task_(env_.now_function(), env_.task_runner()),
      console_update_task_(env_.now_function(), env_.task_runner()) {
  if (settings_.should_include_audio) {
    OSP_CHECK(senders.audio_config.codec == AudioCodec::kOpus);
    audio_encoder_ = std::make_unique<StreamingOpusEncoder>(
        senders.audio_config.channels,
        StreamingOpusEncoder::kDefaultCastAudioFramesPerSecond,
        std::move(senders.audio_sender));
  }
  if (!senders.video_config.resolutions.empty()) {
    target_resolution_ = senders.video_config.resolutions[0];
  }
  OSP_CHECK(senders.video_config.codec == VideoCodec::kVp8 ||
            senders.video_config.codec == VideoCodec::kVp9 ||
            senders.video_config.codec == VideoCodec::kAv1 ||
            senders.video_config.codec == VideoCodec::kH264 ||
            senders.video_config.codec == VideoCodec::kHevc);
  OSP_LOG_INFO << "Max allowed media bitrate (audio + video) will be "
               << settings_.max_bitrate;
  bandwidth_being_utilized_ = settings_.max_bitrate / 2;
  UpdateEncoderBitrates();

  if (settings_.enable_performance_overlay) {
#if defined(CAST_STANDALONE_SENDER_HAVE_PERFORMANCE_OVERLAY)
    performance_overlay_.emplace(settings_.overlay_font_path);
#else
    OSP_LOG_WARN << "--performance-overlay requested, but this build does not "
                    "have Rust support enabled.";
#endif
  }
  if (!settings_.path_to_file.empty()) {
    next_task_.Schedule([this] { SendFileAgain(); }, Alarm::kImmediately);
  }
}

LoopingFileSender::~LoopingFileSender() {
  if (sws_context_) {
    sws_freeContext(sws_context_);
    sws_context_ = nullptr;
  }
}

void LoopingFileSender::SetPlaybackRate(double rate) {
  if (video_capturer_) {
    video_capturer_->SetPlaybackRate(rate);
  }
  if (audio_capturer_) {
    audio_capturer_->SetPlaybackRate(rate);
  }
}

void LoopingFileSender::OnInputMessage(InputMessage message) {
  const auto now = env_.now();
  for (const auto& event : message.events()) {
    if (event.type() == InputMessage::INPUT_TYPE_MOUSE_DOWN &&
        event.has_mouse_event()) {
      active_clicks_.push_back(Click{event.mouse_event().location().x(),
                                     event.mouse_event().location().y(), now,
                                     now + std::chrono::milliseconds(500)});
    }
  }
}

void LoopingFileSender::OnStatisticsUpdated(const SenderStats& stats) {
  // Recent latency statistics are zero if no samples arrived in the window.
  const auto get_recent_latency =
      [](const SenderStats::StatisticsList& statistics,
         StatisticType type) -> std::optional<Clock::duration> {
    const double latency_ms = statistics[static_cast<size_t>(type)];
    if (!std::isfinite(latency_ms) || latency_ms <= 0.0) {
      return std::nullopt;
    }
    return std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double, std::milli>(latency_ms));
  };
  video_queueing_latency_ = get_recent_latency(
      stats.video_statistics, StatisticType::kRecentQueueingLatencyMs);
  video_network_latency_ = get_recent_latency(
      stats.video_statistics, StatisticType::kRecentNetworkLatencyMs);
  video_e2e_latency_ = get_recent_latency(
      stats.video_statistics, StatisticType::kRecentEndToEndLatencyMs);
  audio_e2e_latency_ = get_recent_latency(
      stats.audio_statistics, StatisticType::kRecentEndToEndLatencyMs);

  const auto get_count = [](const SenderStats::StatisticsList& statistics,
                            StatisticType type) -> uint64_t {
    const double value = statistics[static_cast<size_t>(type)];
    if (!std::isfinite(value) || value <= 0.0) {
      return 0;
    }
    return static_cast<uint64_t>(std::llround(value));
  };
  late_video_frames_ =
      get_count(stats.video_statistics, StatisticType::kNumLateFrames);

  const PacketCountSample sample{
      .packets_sent =
          get_count(stats.video_statistics, StatisticType::kNumPacketsSent) +
          get_count(stats.audio_statistics, StatisticType::kNumPacketsSent),
      .packets_retransmitted =
          get_count(stats.video_statistics,
                    StatisticType::kNumPacketsRetransmitted) +
          get_count(stats.audio_statistics,
                    StatisticType::kNumPacketsRetransmitted),
  };
  if (!recent_packet_counts_.empty() &&
      (sample.packets_sent < recent_packet_counts_.back().packets_sent ||
       sample.packets_retransmitted <
           recent_packet_counts_.back().packets_retransmitted)) {
    recent_packet_counts_.clear();
  }
  recent_packet_counts_.push_back(sample);
  // SenderStats updates every 500 ms; 5 snapshots span a ~2 s window matching
  // kRecentEndToEndLatencyMs.
  constexpr size_t kRetransmitWindowSamples = 5;
  while (recent_packet_counts_.size() > kRetransmitWindowSamples) {
    recent_packet_counts_.pop_front();
  }
  const PacketCountSample baseline = recent_packet_counts_.size() >= 2
                                         ? recent_packet_counts_.front()
                                         : PacketCountSample{};
  const uint64_t delta_sent = sample.packets_sent - baseline.packets_sent;
  const uint64_t delta_retransmitted =
      sample.packets_retransmitted - baseline.packets_retransmitted;
  const uint64_t total_transmitted = delta_sent + delta_retransmitted;
  if (total_transmitted > 0) {
    retransmit_rate_percent_ = 100.0 *
                               static_cast<double>(delta_retransmitted) /
                               static_cast<double>(total_transmitted);
  }
}

void LoopingFileSender::UpdateEncoderBitrates() {
  int video_bitrate = bandwidth_being_utilized_;
  if (audio_encoder_) {
    if (bandwidth_being_utilized_ >= kHighBandwidthThreshold) {
      audio_encoder_->UseHighQuality();
    } else {
      audio_encoder_->UseStandardQuality();
    }
    video_bitrate -= audio_encoder_->GetBitrate();
  }
  TRACE_SCOPED2(TraceCategory::kStandaloneSender, "UpdateEncoderBitrates",
                "video_bitrate", video_bitrate, "utilized_bandwidth",
                bandwidth_being_utilized_);
  video_encoder_->SetTargetBitrate(video_bitrate);
}

void LoopingFileSender::ControlForNetworkCongestion() {
  bandwidth_estimate_ = session_->GetEstimatedNetworkBandwidth();
  if (bandwidth_estimate_ > 0) {
    // Don't ever try to use *all* of the network bandwidth! However, don't go
    // below the absolute minimum requirement either.
    constexpr double kGoodNetworkCitizenFactor = 0.8;
    const int usable_bandwidth = std::max<int>(
        kGoodNetworkCitizenFactor * bandwidth_estimate_, kMinRequiredBitrate);

    // See "congestion control" discussion in the class header comments for
    // BandwidthEstimator.
    if (usable_bandwidth > bandwidth_being_utilized_) {
      constexpr double kConservativeIncrease = 1.1;
      bandwidth_being_utilized_ = std::min<int>(
          bandwidth_being_utilized_ * kConservativeIncrease, usable_bandwidth);
    } else {
      bandwidth_being_utilized_ = usable_bandwidth;
    }

    // Repsect the user's maximum bitrate setting.
    bandwidth_being_utilized_ =
        std::min(bandwidth_being_utilized_, settings_.max_bitrate);

    UpdateEncoderBitrates();
  } else {
    // There is no current bandwidth estimate. So, nothing should be adjusted.
  }

  next_task_.ScheduleFromNow([this] { ControlForNetworkCongestion(); },
                             kCongestionCheckInterval);
}

void LoopingFileSender::SendFileAgain() {
  OSP_LOG_INFO << "Sending " << settings_.path_to_file
               << " (starts in one second)...";
  TRACE_DEFAULT_SCOPED(TraceCategory::kStandaloneSender);

  OSP_CHECK_EQ(num_capturers_running_, 0);
  num_capturers_running_ = settings_.should_include_audio ? 2 : 1;
  capture_begin_time_ = latest_frame_time_ = env_.now() + seconds(1);
  if (settings_.should_include_audio) {
    audio_capturer_ = std::make_unique<SimulatedAudioCapturer>(
        env_, settings_.path_to_file.c_str(), audio_encoder_->num_channels(),
        audio_encoder_->sample_rate(), *capture_begin_time_, *this);
  }
  video_capturer_ = std::make_unique<SimulatedVideoCapturer>(
      env_, settings_.path_to_file.c_str(), *capture_begin_time_, *this);

  next_task_.ScheduleFromNow([this] { ControlForNetworkCongestion(); },
                             kCongestionCheckInterval);
  console_update_task_.Schedule([this] { UpdateStatusOnConsole(); },
                                *capture_begin_time_);
}

void LoopingFileSender::OnAudioData(const float* interleaved_samples,
                                    int num_samples,
                                    Clock::time_point capture_begin_time,
                                    Clock::time_point capture_end_time,
                                    Clock::time_point reference_time) {
  TRACE_SCOPED2(TraceCategory::kStandaloneSender, "OnAudioData", "num_samples",
                std::to_string(num_samples), "reference_time",
                ToString(reference_time));
  latest_frame_time_ =
      std::max(reference_time, latest_frame_time_.value_or(reference_time));
  if (audio_encoder_) {
    audio_encoder_->EncodeAndSend(interleaved_samples, num_samples,
                                  capture_begin_time, capture_end_time,
                                  reference_time);
  }
}

void LoopingFileSender::OnVideoFrame(const AVFrame& av_frame,
                                     Clock::time_point capture_begin_time,
                                     Clock::time_point capture_end_time,
                                     Clock::time_point reference_time) {
  TRACE_SCOPED1(TraceCategory::kStandaloneSender, "OnVideoFrame",
                "reference_time", ToString(reference_time));
  latest_frame_time_ =
      std::max(reference_time, latest_frame_time_.value_or(reference_time));

  YuvPlanes planes = GetVisiblePlanes(av_frame);
  const Resolution source_size{planes.width, planes.height};
  bool owns_planes = false;
  if (target_resolution_) {
    const Resolution dest_size =
        GetMaybeDownscaledResolution(source_size, *target_resolution_);
    if (dest_size != source_size) {
      planes = Downscale(planes, dest_size);
      owns_planes = true;
    }
  }
  // YUV420P subsamples chroma 2x2, and some encoders reject odd sizes, so drop
  // the last column or row of an odd-sized frame.
  planes.width &= ~1;
  planes.height &= ~1;

  // Expire finished click animations up front so we know whether we will write
  // into `planes`. When drawing onto an unscaled frame, copy out of FFmpeg's
  // decoded AVFrame first so we never mutate shared decoder DPB buffers.
  const Clock::time_point now = env_.now();
  std::erase_if(active_clicks_,
                [now](const Click& c) { return c.end_time < now; });
  const bool will_draw_overlay =
#if defined(CAST_STANDALONE_SENDER_HAVE_PERFORMANCE_OVERLAY)
      performance_overlay_.has_value() && last_video_stats_.has_value();
#else
      false;
#endif
  if (!owns_planes && (!active_clicks_.empty() || will_draw_overlay)) {
    planes = CopyToScratchBuffer(planes);
    owns_planes = true;
  }

  DrawAnimations(planes);
#if defined(CAST_STANDALONE_SENDER_HAVE_PERFORMANCE_OVERLAY)
  // The overlay is drawn after any downscaling, so it is sized for and legible
  // at the encoded resolution. Encoder stats only become available after a
  // frame is encoded, so the overlay drawn onto this frame reflects the most
  // recently encoded frame.
  if (will_draw_overlay) {
    const Sender* const sender =
        video_encoder_ ? video_encoder_->sender() : nullptr;
    double fps = 0.0;
    if (recent_encoded_frame_times_.size() >= 2) {
      const double span_seconds =
          std::chrono::duration<double>(recent_encoded_frame_times_.back() -
                                        recent_encoded_frame_times_.front())
              .count();
      if (span_seconds > 0.0) {
        fps = static_cast<double>(recent_encoded_frame_times_.size() - 1) /
              span_seconds;
      }
    }
    if (fps <= 0.0 &&
        last_video_stats_->frame_duration > Clock::duration::zero()) {
      fps =
          1.0 / std::chrono::duration<double>(last_video_stats_->frame_duration)
                    .count();
    }

    // SenderImpl::GetInFlightMediaDuration() expects the next not-yet-enqueued
    // frame's RTP timestamp so it can include the newest in-flight frame's
    // duration.
    const RtpTimeTicks next_rtp_timestamp =
        sender
            ? last_video_stats_->rtp_timestamp +
                  RtpTimeDelta::FromDuration(last_video_stats_->frame_duration,
                                             sender->config().rtp_timebase)
            : RtpTimeTicks{};

    const PerformanceOverlayMetrics metrics{
        .video_codec = settings_.codec,
        .audio_codec =
            audio_encoder_ ? AudioCodec::kOpus : AudioCodec::kNotSpecified,
        .audio_bitrate_bps = audio_encoder_ ? audio_encoder_->GetBitrate() : 0,
        .is_remoting = settings_.use_remoting,
        .source_width = source_size.width,
        .source_height = source_size.height,
        .frame_id = last_video_stats_->frame_id,
        .fps = fps,
        .stream_timecode = (latest_frame_time_ && capture_begin_time_)
                               ? (*latest_frame_time_ - *capture_begin_time_)
                               : Clock::duration::zero(),
        .target_bitrate_bps =
            video_encoder_ ? video_encoder_->GetTargetBitrate() : 0,
        .estimated_bandwidth_bps = bandwidth_estimate_,
        .quantizer = last_video_stats_->quantizer,
        .rtt = sender ? sender->GetCurrentRoundTripTime()
                      : Clock::duration::zero(),
        .in_flight_frames = sender ? sender->GetInFlightFrameCount() : 0,
        .in_flight_duration =
            sender ? sender->GetInFlightMediaDuration(next_rtp_timestamp)
                   : Clock::duration::zero(),
        .max_in_flight_duration = sender ? sender->GetMaxInFlightMediaDuration()
                                         : Clock::duration::zero(),
        .target_playout_delay = sender ? sender->config().target_playout_delay
                                       : std::chrono::milliseconds::zero(),
        .dropped_frames =
            video_encoder_ ? video_encoder_->dropped_frame_count() : 0,
        .video_queueing_latency = video_queueing_latency_,
        .video_network_latency = video_network_latency_,
        .video_e2e_latency = video_e2e_latency_,
        .audio_e2e_latency = audio_encoder_ ? audio_e2e_latency_ : std::nullopt,
        .late_video_frames = late_video_frames_,
        .retransmit_rate_percent = retransmit_rate_percent_,
        .encode_wall_time = last_video_stats_->encode_wall_time,
        .encoded_frame_bytes = last_video_stats_->encoded_size,
        .time_utilization = last_video_stats_->time_utilization(),
        .space_utilization = last_video_stats_->space_utilization(),
        .entropy_utilization = last_video_stats_->entropy_utilization(),
    };
    performance_overlay_->Draw(
        performance_metrics_smoother_.Update(now, metrics), planes);
  }
#endif

  StreamingVideoEncoder::VideoFrame frame{};
  frame.width = planes.width;
  frame.height = planes.height;
  frame.yuv_planes[0] = planes.y.data.data();
  frame.yuv_planes[1] = planes.u.data.data();
  frame.yuv_planes[2] = planes.v.data.data();
  frame.yuv_strides[0] = planes.y.stride;
  frame.yuv_strides[1] = planes.u.stride;
  frame.yuv_strides[2] = planes.v.stride;
  frame.capture_begin_time = capture_begin_time;
  frame.capture_end_time = capture_end_time;

  video_encoder_->EncodeAndSend(
      frame, reference_time, [this](StreamingVideoEncoder::Stats stats) {
        const Clock::time_point now = env_.now();
        recent_encoded_frame_times_.push_back(now);
        const Clock::time_point cutoff = now - std::chrono::seconds(1);
        while (recent_encoded_frame_times_.size() > 2 &&
               recent_encoded_frame_times_.front() < cutoff) {
          recent_encoded_frame_times_.pop_front();
        }
        last_video_stats_ = stats;
      });
}

void LoopingFileSender::UpdateStatusOnConsole() {
  const Clock::duration elapsed =
      latest_frame_time_.value_or(Clock::time_point{}) -
      capture_begin_time_.value_or(Clock::time_point{});
  // The control codes here attempt to erase the current line the cursor is
  // on, and then print out the updated status text. If the terminal does not
  // support simple ANSI escape codes, the following will still work, but
  // there might sometimes be old status lines not getting erased (i.e., just
  // partially overwritten).
  OSP_VLOG << "LoopingFileSender: At " << elapsed
           << " in file (est. network bandwidth: " << bandwidth_estimate_ / 1024
           << ").";
  console_update_task_.ScheduleFromNow([this] { UpdateStatusOnConsole(); },
                                       kConsoleUpdateInterval);
}

void LoopingFileSender::DrawAnimations(YuvPlanes& planes) {
  const auto now = env_.now();
  // Remove clicks that have exceeded their 500ms display duration.
  std::erase_if(active_clicks_,
                [now](const Click& c) { return c.end_time < now; });

  if (active_clicks_.empty()) {
    return;
  }

  const int frame_width = planes.width;
  const int frame_height = planes.height;

  for (const auto& click : active_clicks_) {
    // Map the click coordinates from the receiver's logical display space
    // to the sender's actual video frame resolution.
    const float scale_x = static_cast<float>(frame_width);
    const float scale_y = static_cast<float>(frame_height);
    const int center_x = static_cast<int>(std::round(click.x * scale_x));
    const int center_y = static_cast<int>(std::round(click.y * scale_y));

    // Calculate animation progress (0.0 to 1.0) and the resulting ring radius.
    const double duration = (click.end_time - click.start_time).count();
    const double elapsed = (now - click.start_time).count();
    const double progress = std::clamp(elapsed / duration, 0.0, 1.0);

    const float radius = static_cast<float>(5.0 + 40.0 * progress);
    const float thickness = 3.0f;
    const float inner_radius_sq = std::pow(radius - thickness, 2);
    const float outer_radius_sq = std::pow(radius, 2);

    // Iterate over a bounding box for the ring and draw pixels that fall
    // within the calculated thickness.
    const int box_size = static_cast<int>(radius) + 1;
    for (int dy = -box_size; dy <= box_size; ++dy) {
      for (int dx = -box_size; dx <= box_size; ++dx) {
        const float dist_sq = static_cast<float>(dx * dx + dy * dy);
        if (dist_sq >= inner_radius_sq && dist_sq <= outer_radius_sq) {
          const int px = center_x + dx;
          const int py = center_y + dy;

          if (px >= 0 && px < frame_width && py >= 0 && py < frame_height) {
            // In YUV, pure white is represented by maximum luminance (Y=255)
            // and neutral chrominance (U=128, V=128).
            planes.y.data[py * planes.y.stride + px] = 255;

            // Chrominance (U/V) planes are sub-sampled 2x2 in YUV420p.
            if (px % 2 == 0 && py % 2 == 0) {
              planes.u.data[(py / 2) * planes.u.stride + (px / 2)] = 128;
              planes.v.data[(py / 2) * planes.v.stride + (px / 2)] = 128;
            }
          }
        }
      }
    }
  }
}

YuvPlanes LoopingFileSender::Downscale(const YuvPlanes& source,
                                       Resolution dest_size) {
  sws_context_ = sws_getCachedContext(sws_context_, source.width, source.height,
                                      AV_PIX_FMT_YUV420P, dest_size.width,
                                      dest_size.height, AV_PIX_FMT_YUV420P,
                                      SWS_BILINEAR, nullptr, nullptr, nullptr);
  OSP_CHECK(sws_context_);

  // 32-byte stride alignment for SIMD and encoder efficiency.
  const int y_stride = (dest_size.width + 31) & ~31;
  const int uv_stride = ((dest_size.width + 1) / 2 + 31) & ~31;
  const size_t y_size = static_cast<size_t>(y_stride) * dest_size.height;
  const size_t uv_size =
      static_cast<size_t>(uv_stride) * ((dest_size.height + 1) / 2);
  scaled_yuv_buffer_.resize(y_size + 2 * uv_size);

  const std::span<uint8_t> buffer(scaled_yuv_buffer_);
  YuvPlanes dest{.width = dest_size.width,
                 .height = dest_size.height,
                 .y = {buffer.subspan(0, y_size), y_stride},
                 .u = {buffer.subspan(y_size, uv_size), uv_stride},
                 .v = {buffer.subspan(y_size + uv_size, uv_size), uv_stride}};

  // sws_scale() takes up to four planes. The fourth one is for alpha, which
  // YUV420P does not have.
  const std::array<const uint8_t*, 4> source_data = {
      source.y.data.data(), source.u.data.data(), source.v.data.data(),
      nullptr};
  const std::array<int, 4> source_strides = {source.y.stride, source.u.stride,
                                             source.v.stride, 0};
  const std::array<uint8_t*, 4> dest_data = {
      dest.y.data.data(), dest.u.data.data(), dest.v.data.data(), nullptr};
  const std::array<int, 4> dest_strides = {dest.y.stride, dest.u.stride,
                                           dest.v.stride, 0};
  const int scaled_height =
      sws_scale(sws_context_, source_data.data(), source_strides.data(), 0,
                source.height, dest_data.data(), dest_strides.data());
  OSP_CHECK_EQ(scaled_height, dest.height);
  return dest;
}

YuvPlanes LoopingFileSender::CopyToScratchBuffer(const YuvPlanes& source) {
  // 32-byte stride alignment for SIMD and encoder efficiency.
  const int y_stride = (source.width + 31) & ~31;
  const int uv_width = (source.width + 1) / 2;
  const int uv_height = (source.height + 1) / 2;
  const int uv_stride = (uv_width + 31) & ~31;
  const size_t y_size = static_cast<size_t>(y_stride) * source.height;
  const size_t uv_size = static_cast<size_t>(uv_stride) * uv_height;
  scaled_yuv_buffer_.resize(y_size + 2 * uv_size);

  const std::span<uint8_t> buffer(scaled_yuv_buffer_);
  YuvPlanes dest{.width = source.width,
                 .height = source.height,
                 .y = {buffer.subspan(0, y_size), y_stride},
                 .u = {buffer.subspan(y_size, uv_size), uv_stride},
                 .v = {buffer.subspan(y_size + uv_size, uv_size), uv_stride}};

  const auto copy_plane = [](const Plane& src, Plane& dst, int width,
                             int height) {
    for (int row = 0; row < height; ++row) {
      std::copy_n(src.data.data() + static_cast<size_t>(row) * src.stride,
                  width,
                  dst.data.data() + static_cast<size_t>(row) * dst.stride);
    }
  };
  copy_plane(source.y, dest.y, source.width, source.height);
  copy_plane(source.u, dest.u, uv_width, uv_height);
  copy_plane(source.v, dest.v, uv_width, uv_height);
  return dest;
}

void LoopingFileSender::OnEndOfFile(SimulatedCapturer* capturer) {
  OSP_LOG_INFO << "The " << ToTrackName(capturer)
               << " capturer has reached the end of the media stream.";
  --num_capturers_running_;
  if (num_capturers_running_ == 0) {
    console_update_task_.Cancel();

    if (settings_.should_loop_video) {
      OSP_DLOG_INFO << "Starting the media stream over again.";
      next_task_.Schedule([this] { SendFileAgain(); }, Alarm::kImmediately);
    } else {
      OSP_DLOG_INFO << "Video complete. Exiting...";
      shutdown_callback_();
    }
  }
}

void LoopingFileSender::OnError(SimulatedCapturer* capturer,
                                const std::string& message) {
  OSP_LOG_ERROR << "The " << ToTrackName(capturer)
                << " has failed: " << message;
  --num_capturers_running_;
  // If both fail, the application just pauses. This accounts for things like
  // "file not found" errors. However, if only one track fails, then keep
  // going.
}

const char* LoopingFileSender::ToTrackName(SimulatedCapturer* capturer) const {
  if (capturer == audio_capturer_.get()) {
    return "audio";
  } else if (capturer == video_capturer_.get()) {
    return "video";
  } else {
    OSP_NOTREACHED();
  }
}

std::unique_ptr<StreamingVideoEncoder> LoopingFileSender::CreateVideoEncoder(
    const StreamingVideoEncoder::Parameters& params,
    TaskRunner& task_runner,
    std::unique_ptr<Sender> sender) {
  switch (params.codec) {
    case VideoCodec::kVp8:
    case VideoCodec::kVp9:
      return std::make_unique<StreamingVpxEncoder>(params, task_runner,
                                                   std::move(sender));
    case VideoCodec::kAv1:
#if defined(CAST_STANDALONE_SENDER_HAVE_LIBAOM)
      return std::make_unique<StreamingAv1Encoder>(params, task_runner,
                                                   std::move(sender));
#else
      OSP_LOG_FATAL << "AV1 codec selected, but could not be used because "
                       "LibAOM not installed.";
      return nullptr;
#endif
    case VideoCodec::kH264:
    case VideoCodec::kHevc:
#if defined(CAST_STANDALONE_SENDER_HAVE_FFMPEG)
      return std::make_unique<StreamingFfmpegEncoder>(params, task_runner,
                                                      std::move(sender));
#else
      OSP_LOG_FATAL
          << "H.264/HEVC codec selected, but could not be used because "
             "FFmpeg not installed.";
      return nullptr;
#endif
    default:
      OSP_LOG_ERROR << "Unsupported codec " << CodecToString(params.codec);
      OSP_NOTREACHED();
  }
}

}  // namespace openscreen::cast
