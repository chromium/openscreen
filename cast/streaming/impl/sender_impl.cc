// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/streaming/impl/sender_impl.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ratio>
#include <utility>

#include "cast/streaming/impl/rtp_defines.h"
#include "cast/streaming/impl/statistics_common.h"
#include "cast/streaming/public/constants.h"
#include "cast/streaming/public/frame_trace_ids.h"
#include "cast/streaming/public/session_config.h"
#include "platform/base/trivial_clock_traits.h"
#include "util/chrono_helpers.h"
#include "util/osp_logging.h"
#include "util/std_util.h"
#include "util/string_util.h"
#include "util/trace_logging.h"

namespace openscreen::cast {
namespace {

// The floor of the in-flight window. See GetMaxInFlightMediaDuration().
//
// The in-flight duration runs from the oldest unACKed frame to the new frame,
// so N unACKed frames that are T apart measure N*T. This floor lets two 30 FPS
// frames wait for an ACK when the next frame arrives. The old 66 ms floor let
// only one wait, because two frames measure 66.67 ms. See crbug.com/498035450.
//
// 30 FPS (kDefaultFrameRate) is the lowest rate we target for fluid video. At
// 60 FPS the floor holds about four frames. At lower rates, such as 24 FPS
// video or a static screen, frames are far enough apart that the older frame
// is usually ACKed first.
//
// The jitter allowance covers capture times, which set the RTP timestamps and
// do not arrive on an exact cadence. Without it, one slightly late frame causes
// a MAX_DURATION_IN_FLIGHT drop. See b/572902679.
constexpr int kMinInFlightFrames = 2;
constexpr Clock::duration kInFlightJitterAllowance =
    Clock::to_duration(milliseconds(15));

using BaselineFrameIntervals =
    std::chrono::duration<int64_t, std::ratio<1, kDefaultFrameRate>>;

// 66,667 us (two 30 FPS frames, rounded up) + 15,000 us = 81,667 us.
constexpr Clock::duration kMinSenderInFlight =
    std::chrono::ceil<Clock::duration>(
        BaselineFrameIntervals(kMinInFlightFrames)) +
    kInFlightJitterAllowance;
static_assert(kMinSenderInFlight == microseconds(81667));

// Maximum media duration attributed to a single inter-frame step when
// computing in-flight media duration. Because EncodedFrame does not carry an
// explicit frame duration, GetInFlightMediaDuration() infers each frame's
// duration from the RTP timestamp delta to the next frame. During static-screen
// capture pauses, low-frame-rate capture (e.g. 10 FPS), or after upstream frame
// drops, that RTP delta can exceed `kMinSenderInFlight` (81.67 ms) for a single
// frame, causing EnqueueFrame() to reject the next frame even when only one
// frame is in flight.
//
// Capping each step at 50 ms (20 FPS, matching Chrome's `kFrameRefreshInterval`
// and just above a 30 FPS interval plus `kInFlightJitterAllowance`) lets 1 to 2
// frames stay in flight at <= 20 FPS (compared to 2 to 4 frames at 30 FPS) for
// typical 100-200 ms playout delays while preventing idle capture gaps from
// triggering false MAX_DURATION_IN_FLIGHT drops. See crbug.com/572902679.
constexpr Clock::duration kMaxUnpausedFrameDuration =
    Clock::to_duration(milliseconds(50));

}  // namespace

using clock_operators::operator<<;

SenderImpl::SenderImpl(Environment& environment,
                       SenderPacketRouter& packet_router,
                       SessionConfig config,
                       RtpPayloadType rtp_payload_type)
    : config_(config),
      packet_router_(packet_router),
      rtcp_session_(config.sender_ssrc,
                    config.receiver_ssrc,
                    environment.now()),
      rtcp_parser_(rtcp_session_, *this),
      sender_report_builder_(rtcp_session_),
      rtp_packetizer_(rtp_payload_type,
                      config.sender_ssrc,
                      packet_router_->max_packet_size()),
      rtp_timebase_(config.rtp_timebase),
      crypto_(config.aes_secret_key, config.aes_iv_mask),
      statistics_dispatcher_(environment),
      target_playout_delay_(config.target_playout_delay),
      now_(environment.now_function()) {
  OSP_CHECK_NE(rtcp_session_.sender_ssrc(), rtcp_session_.receiver_ssrc());
  OSP_CHECK_GT(rtp_timebase_, 0);
  OSP_CHECK_GT(target_playout_delay_, milliseconds::zero());

  pending_sender_report_.reference_time = SenderPacketRouter::kNever;

  packet_router_->OnSenderCreated(rtcp_session_.receiver_ssrc(), this);
}

SenderImpl::~SenderImpl() {
  packet_router_->OnSenderDestroyed(rtcp_session_.receiver_ssrc());
}

void SenderImpl::SetObserver(openscreen::cast::Sender::Observer* observer) {
  OSP_CHECK_NE(observer_, observer);
  observer_ = observer;
}

size_t SenderImpl::GetInFlightFrameCount() const {
  return num_frames_in_flight_;
}

Clock::duration SenderImpl::GetInFlightMediaDuration(
    RtpTimeTicks next_frame_rtp_timestamp) const {
  if (num_frames_in_flight_ == 0) {
    return Clock::duration::zero();  // No frames are currently in-flight.
  }

  // `in_flight_media_duration_` holds the sum of clamped inter-frame durations
  // for all active in-flight frames prior to `last_enqueued_frame_id_`. If
  // `last_enqueued_frame_id_` is itself still active, add its clamped step up
  // to `next_frame_rtp_timestamp`.
  Clock::duration total_duration = in_flight_media_duration_;
  const PendingFrameSlot& newest_slot = get_slot_for(last_enqueued_frame_id_);
  if (newest_slot.is_active_for_frame(last_enqueued_frame_id_)) {
    const auto tail_step =
        (next_frame_rtp_timestamp - newest_slot.frame.rtp_timestamp)
            .ToDuration<Clock::duration>(rtp_timebase_);
    total_duration += std::clamp(tail_step, Clock::duration::zero(),
                                 kMaxUnpausedFrameDuration);
  }
  return total_duration;
}

Clock::duration SenderImpl::GetMaxInFlightMediaDuration() const {
  if (config_.max_in_flight_media_duration) {
    return config_.max_in_flight_media_duration.value();
  }
  // Audio frames are small and each one decodes on its own, so an audio Sender
  // keeps the whole playout delay in flight. The Receiver only gives up on a
  // frame once its playout deadline has passed, so a shorter window drops new
  // audio while the oldest frame can still be retransmitted in time.
  if (config_.stream_type == StreamType::kAudio) {
    return std::max(kMinSenderInFlight,
                    Clock::to_duration(target_playout_delay_));
  }
  // The window limits how much media can wait for an ACK when a new frame is
  // enqueued. With no loss, a frame waits about its send time plus one RTT. A
  // lost packet adds at least one more RTT for the NACK and the retransmit, so
  // the window is 2*RTT. On low-latency networks the floor takes over.
  //
  // TODO(crbug.com/572902679): The window leaves out send time. At the default
  // 24 Mbps burst rate, a large key frame can take several frame intervals to
  // send. Chrome also counts frames in the encoder against this window.
  //
  // The window is capped at two thirds of the playout delay. The oldest frame
  // in flight then still has a third of the playout delay to be retransmitted
  // and played out, and the Sender drops frames instead of buffering once the
  // round-trip time grows past that. A tighter cap (a third of the playout
  // delay, see crbug.com/498035450) was below the floor for every playout delay
  // under about 245 ms, so the window was fixed at the floor. Any link with a
  // round-trip time above about 80 ms then dropped about every other frame
  // even with no packet loss, because each frame waits about one round trip
  // for its ACK.
  //
  // Note: the upper bound is held at or above `kMinSenderInFlight` so the
  // std::clamp() bounds remain well-ordered even for very small playout delays.
  const Clock::duration max_in_flight = std::max(
      kMinSenderInFlight, Clock::to_duration(target_playout_delay_) * 2 / 3);
  return std::clamp(round_trip_time_ * 2, kMinSenderInFlight, max_in_flight);
}

bool SenderImpl::NeedsKeyFrame() const {
  return last_enqueued_key_frame_id_ <= picture_lost_at_frame_id_;
}

FrameId SenderImpl::GetNextFrameId() const {
  return last_enqueued_frame_id_ + 1;
}

Clock::duration SenderImpl::GetCurrentRoundTripTime() const {
  return round_trip_time_;
}

openscreen::cast::Sender::EnqueueFrameResult SenderImpl::EnqueueFrame(
    const EncodedFrame& frame) {
  // Assume the fields of the `frame` have all been set correctly, with
  // monotonically increasing timestamps and a valid pointer to the data.
  OSP_CHECK_EQ(frame.frame_id, GetNextFrameId());
  OSP_CHECK_GE(frame.referenced_frame_id, FrameId::first());
  if (frame.frame_id != FrameId::first()) {
    OSP_CHECK_GT(frame.rtp_timestamp, pending_sender_report_.rtp_timestamp);
    if (frame.reference_time <= pending_sender_report_.reference_time) {
      OSP_DLOG_WARN << "Frame " << frame.frame_id
                    << " has non-monotonic reference_time: "
                    << frame.reference_time
                    << " <= " << pending_sender_report_.reference_time;
    }
  }
  OSP_CHECK(frame.data.data());

  // The library's frame lifecycle trace events are only emitted for frames
  // that are accepted (i.e., after all of the early-return checks below pass),
  // so that a rejected frame that is later re-submitted with the same RTP
  // timestamp does not produce duplicated library events. Note that embedders
  // may have already emitted events on the same flow (e.g., during encode).
  const Clock::time_point enqueue_start_time = now_();

  // Check whether enqueuing the frame would exceed the design limit for the
  // span of FrameIds. Even if `num_frames_in_flight_` is less than
  // kMaxUnackedFrames, it's the span of FrameIds that is restricted.
  if ((frame.frame_id - checkpoint_frame_id_) > kMaxUnackedFrames) {
    return REACHED_ID_SPAN_LIMIT;
  }

  // Check whether enqueuing the frame would exceed the current maximum media
  // duration limit.
  const auto in_flight_duration = GetInFlightMediaDuration(frame.rtp_timestamp);
  const auto max_duration = GetMaxInFlightMediaDuration();
  if (in_flight_duration > max_duration) {
    OSP_LOG_WARN << "MAX_DURATION_IN_FLIGHT check failed: frame_id="
                 << frame.frame_id
                 << ", in_flight_duration=" << in_flight_duration
                 << ", max_duration=" << max_duration
                 << ", target_playout_delay=" << target_playout_delay_
                 << ", round_trip_time=" << round_trip_time_
                 << ", SSRC=" << config_.sender_ssrc;
    return MAX_DURATION_IN_FLIGHT;
  }

  // Encrypt the frame and initialize the slot tracking its sending.
  PendingFrameSlot& slot = get_slot_for(frame.frame_id);
  OSP_CHECK(!slot.is_active_for_frame(frame.frame_id));
  crypto_.Encrypt(frame, slot.frame);
  const int packet_count = rtp_packetizer_.ComputeNumberOfPackets(slot.frame);
  if (packet_count <= 0) {
    slot.Reset();
    return PAYLOAD_TOO_LARGE;
  }
  slot.send_flags.Resize(packet_count, BitVector::SET);
  slot.packet_sent_times.assign(packet_count, SenderPacketRouter::kNever);
  slot.media_duration = Clock::duration::zero();

  if (last_enqueued_frame_id_ != FrameId::leader()) {
    PendingFrameSlot& prev_slot = get_slot_for(last_enqueued_frame_id_);
    if (prev_slot.is_active_for_frame(last_enqueued_frame_id_)) {
      const auto prev_duration =
          (slot.frame.rtp_timestamp - prev_slot.frame.rtp_timestamp)
              .ToDuration<Clock::duration>(rtp_timebase_);
      prev_slot.media_duration = std::clamp(
          prev_duration, Clock::duration::zero(), kMaxUnpausedFrameDuration);
      in_flight_media_duration_ += prev_slot.media_duration;
    }
  }

  // Officially record the "enqueue."
  ++num_frames_in_flight_;
  last_enqueued_frame_id_ = slot.frame.frame_id;
  OSP_CHECK_LE(
      num_frames_in_flight_,
      static_cast<size_t>(last_enqueued_frame_id_ - checkpoint_frame_id_));
  if (slot.frame.dependency == EncodedFrame::Dependency::kKeyFrame) {
    last_enqueued_key_frame_id_ = slot.frame.frame_id;
    last_enqueued_key_frame_time_ = now_();
  }

  const TraceId flow_id =
      GetRtpTimestampFlowId(config_.sender_ssrc, frame.rtp_timestamp);
  // The capture timestamps are optional (they default to
  // Clock::time_point::min()), and are provided by the embedder. If they are
  // not provided, the flow begins at "Frame.Enqueuing" instead.
  const bool has_capture_begin_time =
      frame.capture_begin_time != Clock::time_point::min();
  if (has_capture_begin_time) {
    TRACE_FLOW_BEGIN_WITH_TIME(TraceCategory::kSender, "Frame.Capture", flow_id,
                               frame.capture_begin_time);
    if (frame.capture_end_time != Clock::time_point::min()) {
      TRACE_FLOW_STEP_WITH_TIME(TraceCategory::kSender, "Frame.Capture.End",
                                flow_id, frame.capture_end_time);
    }
    TRACE_FLOW_STEP_WITH_TIME(TraceCategory::kSender, "Frame.Enqueuing",
                              flow_id, enqueue_start_time);
  } else {
    TRACE_FLOW_BEGIN_WITH_TIME(TraceCategory::kSender, "Frame.Enqueuing",
                               flow_id, enqueue_start_time);
  }
  TRACE_FLOW_STEP_WITH_TIME(TraceCategory::kSender, "Frame.Enqueued", flow_id,
                            now_());

  // Update the target playout delay, if necessary.
  if (slot.frame.new_playout_delay > milliseconds::zero()) {
    target_playout_delay_ = slot.frame.new_playout_delay;
    playout_delay_change_at_frame_id_ = slot.frame.frame_id;
  }

  // Update the lip-sync information for the next Sender Report, ensuring that
  // the reference time is monotonically increasing.
  pending_sender_report_.reference_time =
      frame.frame_id == FrameId::first()
          ? slot.frame.reference_time
          : std::max(slot.frame.reference_time,
                     pending_sender_report_.reference_time);
  pending_sender_report_.rtp_timestamp = slot.frame.rtp_timestamp;

  // If the round trip time hasn't been computed yet, immediately send a RTCP
  // packet (i.e., before the RTP packets are sent). The RTCP packet will
  // provide a Sender Report which contains the required lip-sync information
  // the Receiver needs for timing the media playout.
  //
  // Detail: Working backwards, if the round trip time is not known, then this
  // Sender has never processed a Receiver Report. Thus, the Receiver has never
  // provided a Receiver Report, which it can only do after having processed a
  // Sender Report from this Sender. Thus, this Sender really needs to send
  // that, right now!
  if (round_trip_time_ == Clock::duration::zero()) {
    packet_router_->RequestRtcpSend(rtcp_session_.receiver_ssrc());
  }

  // Re-activate RTP sending if it was suspended.
  packet_router_->RequestRtpSend(rtcp_session_.receiver_ssrc());
  statistics_dispatcher_.DispatchEnqueueEvents(config_.stream_type, frame);

  TRACE_FLOW_STEP_WITH_TIME(TraceCategory::kSender, "Frame.Enqueuing.End",
                            flow_id, now_());

  return OK;
}

void SenderImpl::CancelInFlightData() {
  TRACE_DEFAULT_SCOPED1(
      TraceCategory::kSender, "frames_in_flight",
      std::to_string(last_enqueued_frame_id_ - checkpoint_frame_id_));

  while (checkpoint_frame_id_ < last_enqueued_frame_id_) {
    ++checkpoint_frame_id_;
    CancelPendingFrame(checkpoint_frame_id_, /*was_acked*/ false);
  }
  // Advance `latest_expected_frame_id_` to match `checkpoint_frame_id_` so
  // `ChooseKickstartPacket()` does not attempt to kickstart a canceled frame
  // before a new frame is enqueued.
  latest_expected_frame_id_ =
      std::max(latest_expected_frame_id_, checkpoint_frame_id_);
  DispatchCancellations();
}

void SenderImpl::ReportFrameDropEvent(FrameId frame_id,
                                      RtpTimeTicks rtp_timestamp,
                                      Clock::time_point drop_time) {
  statistics_dispatcher_.DispatchFrameDropEvent(config_.stream_type, frame_id,
                                                rtp_timestamp, drop_time);
}

void SenderImpl::OnReceivedRtcpPacket(Clock::time_point arrival_time,
                                      ByteView packet) {
  rtcp_packet_arrival_time_ = arrival_time;
  // This call to Parse() invoke zero or more of the OnReceiverXYZ() methods in
  // the current call stack:
  if (rtcp_parser_.Parse(packet, last_enqueued_frame_id_)) {
    packet_router_->OnRtcpReceived(arrival_time, round_trip_time_);
  }
}

ByteBuffer SenderImpl::GetRtcpPacketForImmediateSend(
    Clock::time_point send_time,
    ByteBuffer buffer) {
  if (pending_sender_report_.reference_time == SenderPacketRouter::kNever) {
    // Cannot send a report if one is not available (i.e., a frame has never
    // been enqueued).
    return buffer.subspan(0, 0);
  }

  // The Sender Report to be sent is a snapshot of the "pending Sender Report,"
  // but with its timestamp fields modified. First, the reference time is set to
  // the RTCP packet's send time. Then, the corresponding RTP timestamp is
  // translated to match (for lip-sync).
  RtcpSenderReport sender_report = pending_sender_report_;
  sender_report.reference_time = send_time;
  sender_report.rtp_timestamp += RtpTimeDelta::FromDuration(
      sender_report.reference_time - pending_sender_report_.reference_time,
      rtp_timebase_);
  if (first_sender_report_time_ == SenderPacketRouter::kNever) {
    first_sender_report_time_ = send_time;
  }

  return sender_report_builder_.BuildPacket(sender_report, buffer).first;
}

ByteBuffer SenderImpl::GetRtpPacketForImmediateSend(Clock::time_point send_time,
                                                    ByteBuffer buffer) {
  ChosenPacket chosen = ChooseNextRtpPacketNeedingSend();

  // If no packets need sending (i.e., all packets have been sent at least once
  // and do not need to be re-sent yet), check whether a Kickstart packet should
  // be sent. It's possible that there has been complete packet loss of some
  // frames, and the Receiver may not be aware of the existence of the latest
  // frame(s). Kickstarting is the only way the Receiver can discover the newer
  // frames it doesn't know about.
  bool should_kickstart = false;
  if (!chosen) {
    const ChosenPacketAndWhen kickstart = ChooseKickstartPacket();
    if (kickstart.when > send_time) {
      // Nothing to send, so return "empty" signal to the packet router. The
      // packet router will suspend RTP sending until this Sender explicitly
      // resumes it.
      return buffer.subspan(0, 0);
    }
    chosen = kickstart;
    OSP_CHECK(chosen);
    should_kickstart = true;
  }

  const bool is_retransmission =
      chosen.slot->packet_sent_times[chosen.packet_id] !=
      SenderPacketRouter::kNever;
  last_rtp_packet_was_retransmission_ = is_retransmission;

  if (should_kickstart) {
    OSP_LOG_INFO << "Sending KICKSTART for frame "
                 << chosen.slot->frame.frame_id
                 << ", packet_id=" << chosen.packet_id;
  } else if (is_retransmission) {
    OSP_LOG_INFO << "RETRANSMITTING frame " << chosen.slot->frame.frame_id
                 << ", packet_id=" << chosen.packet_id;
  }

  const ByteBuffer result = rtp_packetizer_.GeneratePacket(
      chosen.slot->frame, chosen.packet_id, buffer);
  chosen.slot->send_flags.Clear(chosen.packet_id);
  chosen.slot->packet_sent_times[chosen.packet_id] = send_time;

  ++pending_sender_report_.send_packet_count;
  // According to RFC3550, the octet count does not include the RTP header. The
  // following is just a good approximation, however, because the header size
  // will very infrequently be 4 bytes greater (see
  // RtpPacketizer::kAdaptiveLatencyHeaderSize). No known Cast Streaming
  // Receiver implementations use this for anything, and so this should be fine.
  const int approximate_octet_count =
      static_cast<int>(result.size()) - RtpPacketizer::kBaseRtpHeaderSize;
  OSP_CHECK_GE(approximate_octet_count, 0);
  pending_sender_report_.send_octet_count += approximate_octet_count;

  return result;
}

Clock::time_point SenderImpl::GetRtpResumeTime() {
  if (ChooseNextRtpPacketNeedingSend()) {
    return Alarm::kImmediately;
  }
  return ChooseKickstartPacket().when;
}

RtpTimeTicks SenderImpl::GetLastRtpTimestamp() const {
  return pending_sender_report_.rtp_timestamp;
}

bool SenderImpl::WasLastRtpPacketRetransmission() const {
  return last_rtp_packet_was_retransmission_;
}

StreamType SenderImpl::GetStreamType() const {
  return config_.stream_type;
}

void SenderImpl::OnReceiverReferenceTimeAdvanced(
    Clock::time_point reference_time) {
  // Not used.
}

// static
Clock::duration SenderImpl::SmoothRoundTripTime(Clock::duration estimate,
                                                Clock::duration measurement) {
  // Measurements typically have high variance, so smooth them with an
  // exponentially-weighted moving average. The filter is asymmetric ("fast
  // attack, slow decay"): it reacts quickly to upward spikes so the Sender
  // notices congestion onset promptly and backs off, but decays slowly on the
  // way down so a single low sample doesn't collapse the estimate. See
  // crbug.com/498036656.
  if (estimate == Clock::duration::zero()) {
    return measurement;
  }
  if (measurement > estimate) {
    // Spike / congestion onset: give the new measurement half the weight so the
    // estimate climbs quickly.
    return (estimate + measurement) / 2;
  }
  // Recovery: give the new measurement 1/8 weight (and the old estimate 7/8) to
  // de-noise, since downward measurements are typically the network settling
  // rather than a sustained improvement.
  constexpr int kInertia = 7;
  return (kInertia * estimate + measurement) / (kInertia + 1);
}

void SenderImpl::OnReceiverReport(const RtcpReportBlock& receiver_report) {
  OSP_CHECK_NE(rtcp_packet_arrival_time_, SenderPacketRouter::kNever);

  // Per RFC 3550 Section 6.4.1, last_status_report_id == 0 means the Receiver
  // has not received a Sender Report yet. Ignore reports with an unset ID,
  // before any Sender Report has been sent, or resolving earlier than the first
  // Sender Report (with a 32 us tolerance, about twice the ~15 us
  // StatusReportId truncation) rather than clamping a bogus multi-hour delay to
  // `target_playout_delay_`.
  if (receiver_report.last_status_report_id == StatusReportId{} ||
      first_sender_report_time_ == SenderPacketRouter::kNever) {
    return;
  }
  const Clock::time_point report_time =
      sender_report_builder_.GetRecentReportTime(
          receiver_report.last_status_report_id, rtcp_packet_arrival_time_);
  constexpr auto kReportIdPrecision = Clock::to_duration(microseconds(32));
  if (report_time + kReportIdPrecision < first_sender_report_time_) {
    return;
  }

  const Clock::duration total_delay = rtcp_packet_arrival_time_ - report_time;
  const auto non_network_delay =
      Clock::to_duration(receiver_report.delay_since_last_report);

  // Round trip time measurement: This is the time elapsed since the Sender
  // Report was sent, minus the time the Receiver did other stuff before sending
  // the Receiver Report back.
  //
  // If the round trip time seems to be less than or equal to zero, assume clock
  // imprecision by one or both peers caused a bad value to be calculated. The
  // true value is likely very close to zero (i.e., this is ideal network
  // behavior); and so just represent this as 75 µs, an optimistic
  // wired-Ethernet LAN ping time.
  constexpr auto kNearZeroRoundTripTime = Clock::to_duration(microseconds(75));
  static_assert(kNearZeroRoundTripTime > Clock::duration::zero(),
                "More precision in Clock::duration needed!");
  const Clock::duration measurement =
      std::max(total_delay - non_network_delay, kNearZeroRoundTripTime);

  // Validate the measurement by using the current target playout delay as a
  // "reasonable upper-bound." It's certainly possible that the actual network
  // round-trip time could exceed the target playout delay, but that would mean
  // the current network performance is totally inadequate for streaming anyway.
  // We cap the measurement here instead of ignoring it so the Sender still
  // backs off its estimates during severe network congestion.
  Clock::duration clamped_measurement = measurement;
  if (clamped_measurement > target_playout_delay_) {
    OSP_LOG_WARN << "Capping round-trip time measurement (" << measurement
                 << ") to the current target playout delay ("
                 << target_playout_delay_ << ").";
    clamped_measurement = target_playout_delay_;
  }

  round_trip_time_ = SmoothRoundTripTime(round_trip_time_, clamped_measurement);
  TRACE_SCOPED1(TraceCategory::kSender, "UpdatedRoundTripTime",
                "round_trip_time", ToString(round_trip_time_));
}

void SenderImpl::OnCastReceiverFrameLogMessages(
    std::vector<RtcpReceiverFrameLogMessage> messages) {
  statistics_dispatcher_.DispatchFrameLogMessages(config_.stream_type,
                                                  messages);
}

void SenderImpl::OnReceiverIndicatesPictureLoss() {
  TRACE_DEFAULT_SCOPED1(TraceCategory::kSender, "last_received_frame_id",
                        picture_lost_at_frame_id_.ToString());
  OSP_LOG_INFO << "Sender received PLI. checkpoint=" << checkpoint_frame_id_
               << ", last_enqueued_keyframe=" << last_enqueued_key_frame_id_;
  // The Receiver will continue the PLI notifications until it has received a
  // key frame. Thus, if a key frame is already in-flight, don't make a state
  // change that would cause this Sender to force another expensive key frame.
  bool keyframe_timed_out = false;
  if (config_.sender_keyframe_cooldown &&
      last_enqueued_key_frame_time_ != SenderPacketRouter::kNever) {
    const auto time_since_last_keyframe =
        now_() - last_enqueued_key_frame_time_;
    keyframe_timed_out =
        time_since_last_keyframe > *config_.sender_keyframe_cooldown;
    if (keyframe_timed_out) {
      OSP_LOG_INFO << "Keyframe in flight timed out: "
                   << time_since_last_keyframe;
    }
  }

  if (checkpoint_frame_id_ < last_enqueued_key_frame_id_ &&
      !keyframe_timed_out) {
    OSP_LOG_INFO << "Sender ignoring PLI: keyframe already in flight";
    return;
  }

  picture_lost_at_frame_id_ =
      std::max(checkpoint_frame_id_, last_enqueued_key_frame_id_);
  OSP_LOG_INFO << "Sender accepted PLI. picture_lost_at_frame_id updated to "
               << picture_lost_at_frame_id_;

  if (observer_) {
    observer_->OnPictureLost();
  }

  // Note: It may seem that all pending frames should be canceled until
  // EnqueueFrame() is called with a key frame. However:
  //
  //   1. The Receiver should still be the main authority on what frames/packets
  //      are being ACK'ed and NACK'ed.
  //
  //   2. It may be desirable for the Receiver to be "limping along" in the
  //      meantime. For example, video may be corrupted but mostly watchable,
  //      and so it's best for the Sender to continue sending the non-key frames
  //      until the Receiver indicates otherwise.
}

void SenderImpl::OnReceiverCheckpoint(FrameId frame_id,
                                      milliseconds playout_delay) {
  TRACE_DEFAULT_SCOPED2(TraceCategory::kSender, "frame_id", frame_id.ToString(),
                        "playout_delay", ToString(playout_delay));
  if (frame_id > last_enqueued_frame_id_) {
    TRACE_SET_RESULT(Error::Code::kParameterOutOfRange);
    OSP_LOG_WARN << "Ignoring checkpoint for " << frame_id
                 << " because this Sender could not have sent any frames after "
                 << last_enqueued_frame_id_ << '.';
    return;
  }
  // CompoundRtcpParser should guarantee this:
  OSP_CHECK_GE(playout_delay, milliseconds::zero());
  while (checkpoint_frame_id_ < frame_id) {
    ++checkpoint_frame_id_;
    PendingFrameSlot& slot = get_slot_for(checkpoint_frame_id_);
    if (slot.is_active_for_frame(checkpoint_frame_id_)) {
      const RtpTimeTicks rtp_timestamp = slot.frame.rtp_timestamp;
      statistics_dispatcher_.DispatchAckEvent(
          config_.stream_type, rtp_timestamp, checkpoint_frame_id_);
      CancelPendingFrame(checkpoint_frame_id_, /*was_acked*/ true);
    }
  }
  latest_expected_frame_id_ = std::max(latest_expected_frame_id_, frame_id);
  DispatchCancellations();

  if (playout_delay != target_playout_delay_ &&
      frame_id >= playout_delay_change_at_frame_id_) {
    OSP_LOG_WARN << "Sender's target playout delay (" << target_playout_delay_
                 << ") disagrees with the Receiver's (" << playout_delay << ")";
  }
}

void SenderImpl::OnReceiverHasFrames(std::vector<FrameId> acks) {
  OSP_DCHECK(!acks.empty() && AreElementsSortedAndUnique(acks));
  TRACE_DEFAULT_SCOPED1(TraceCategory::kSender, "frame_ids", Join(acks));

  if (acks.back() > last_enqueued_frame_id_) {
    TRACE_SET_RESULT(Error::Code::kParameterOutOfRange);
    OSP_LOG_WARN << "Ignoring individual frame ACKs: ACKing frame "
                 << acks.back()
                 << " is invalid because this Sender could not have sent any "
                    "frames after "
                 << last_enqueued_frame_id_ << '.';
    return;
  }

  for (FrameId id : acks) {
    PendingFrameSlot& slot = get_slot_for(id);
    if (slot.is_active_for_frame(id)) {
      const RtpTimeTicks rtp_timestamp = slot.frame.rtp_timestamp;
      statistics_dispatcher_.DispatchAckEvent(config_.stream_type,
                                              rtp_timestamp, id);
    }
    CancelPendingFrame(id, /*was_acked*/ true);
  }
  latest_expected_frame_id_ = std::max(latest_expected_frame_id_, acks.back());
  DispatchCancellations();
}

void SenderImpl::OnReceiverIsMissingPackets(std::vector<PacketNack> nacks) {
  TRACE_DEFAULT_SCOPED1(TraceCategory::kSender, "number_of_packets",
                        std::to_string(nacks.size()));
  OSP_DCHECK(!nacks.empty() && AreElementsSortedAndUnique(nacks));
  OSP_CHECK_NE(rtcp_packet_arrival_time_, SenderPacketRouter::kNever);

  // This is a point-in-time threshold that indicates whether each NACK will
  // trigger a packet retransmit. The threshold is based on the network round
  // trip time because a Receiver's NACK may have been issued while the needed
  // packet was in-flight from the Sender. In such cases, the Receiver's NACK is
  // likely stale and this Sender should not redundantly re-transmit the packet
  // again.
  const Clock::time_point too_recent_a_send_time =
      rtcp_packet_arrival_time_ - round_trip_time_;

  // Iterate over all the NACKs...
  bool need_to_send = false;
  int total_retransmitted_count = 0;
  for (auto nack_it = nacks.begin(); nack_it != nacks.end();) {
    // Find the slot associated with the NACK's frame ID.
    const FrameId frame_id = nack_it->frame_id;
    PendingFrameSlot* slot = nullptr;
    if (frame_id <= last_enqueued_frame_id_) {
      PendingFrameSlot& candidate_slot = get_slot_for(frame_id);
      if (candidate_slot.is_active_for_frame(frame_id)) {
        slot = &candidate_slot;
      }
    }

    // If no slot was found (i.e., the NACK is invalid) for the frame, skip-over
    // all other NACKs for the same frame. While it seems to be a bug that the
    // Receiver would attempt to NACK a frame that does not yet exist, this can
    // happen in rare cases where RTCP packets arrive out-of-order (i.e., the
    // network shuffled them).
    if (!slot) {
      TRACE_SCOPED1(TraceCategory::kSender, "MissingNackSlot", "frame_id",
                    frame_id.ToString());
      for (++nack_it; nack_it != nacks.end() && nack_it->frame_id == frame_id;
           ++nack_it) {
      }
      continue;
    }

    latest_expected_frame_id_ = std::max(latest_expected_frame_id_, frame_id);

    int retransmitted_count = 0;
    int ignored_count = 0;
    const auto HandleIndividualNack = [&](FramePacketId packet_id) {
      if (slot->packet_sent_times[packet_id] <= too_recent_a_send_time) {
        slot->send_flags.Set(packet_id);
        need_to_send = true;
        retransmitted_count++;
      } else {
        ignored_count++;
      }
    };
    const FramePacketId range_end = slot->packet_sent_times.size();
    if (nack_it->packet_id == kAllPacketsLost) {
      for (FramePacketId packet_id = 0; packet_id < range_end; ++packet_id) {
        HandleIndividualNack(packet_id);
      }
      ++nack_it;
    } else {
      for (; nack_it != nacks.end() && nack_it->frame_id == frame_id;
           ++nack_it) {
        if (nack_it->packet_id < range_end) {
          HandleIndividualNack(nack_it->packet_id);
        } else {
          OSP_LOG_WARN
              << "Ignoring NACK for packet that doesn't exist in frame "
              << frame_id << ": " << nack_it->packet_id;
        }
      }
    }

    if (retransmitted_count > 0 || ignored_count > 0) {
      OSP_DLOG_INFO << "Frame " << frame_id
                    << " NACKed. Retransmitted packets: " << retransmitted_count
                    << ", Ignored (too recent): " << ignored_count;
    }
    total_retransmitted_count += retransmitted_count;
  }

  if (total_retransmitted_count > 0 && observer_) {
    observer_->OnPacketsRetransmitted(total_retransmitted_count);
  }

  if (need_to_send) {
    packet_router_->RequestRtpSend(rtcp_session_.receiver_ssrc());
  }
}

SenderImpl::ChosenPacket SenderImpl::ChooseNextRtpPacketNeedingSend() {
  // Find the oldest packet needing to be sent (or re-sent).
  for (FrameId frame_id = checkpoint_frame_id_ + 1;
       frame_id <= last_enqueued_frame_id_; ++frame_id) {
    PendingFrameSlot& slot = get_slot_for(frame_id);
    if (!slot.is_active_for_frame(frame_id)) {
      continue;  // Frame was canceled. None of its packets need to be sent.
    }
    const FramePacketId packet_id = slot.send_flags.FindFirstSet();
    if (packet_id < slot.send_flags.size()) {
      return {&slot, packet_id};
    }
  }

  return {};  // Nothing needs to be sent.
}

SenderImpl::ChosenPacketAndWhen SenderImpl::ChooseKickstartPacket() {
  if (latest_expected_frame_id_ >= last_enqueued_frame_id_) {
    // Since the Receiver must know about all of the frames currently queued, no
    // Kickstart packet is necessary.
    return {};
  }

  // The Kickstart packet is always in the last-enqueued frame, so that the
  // Receiver will know about every frame the Sender has. However, which packet
  // should be chosen? Any would do, since all packets contain the frame's total
  // packet count. For historical reasons, all sender implementations have
  // always just sent the last packet; and so that tradition is continued here.
  ChosenPacketAndWhen chosen;
  chosen.slot = &get_slot_for(last_enqueued_frame_id_);
  // Note: This frame cannot have been canceled since
  // `latest_expected_frame_id_` hasn't yet reached this point.
  OSP_CHECK(chosen.slot->is_active_for_frame(last_enqueued_frame_id_));
  chosen.packet_id = chosen.slot->send_flags.size() - 1;

  const Clock::time_point time_last_sent =
      chosen.slot->packet_sent_times[chosen.packet_id];
  // Sanity-check: This method should not be called to choose a packet while
  // there are still unsent packets.
  OSP_CHECK_NE(time_last_sent, SenderPacketRouter::kNever);

  // The desired Kickstart interval is a fraction of the total
  // `target_playout_delay_`. The reason for the specific ratio here is based on
  // lost knowledge (from legacy implementations); but it makes sense (i.e., to
  // be a good "network citizen") to be less aggressive for larger playout delay
  // windows, and more aggressive for shorter ones to avoid too-late packet
  // arrivals.
  using kWaitFraction = std::ratio<1, 20>;
  const Clock::duration desired_kickstart_interval =
      Clock::to_duration(target_playout_delay_) * kWaitFraction::num /
      kWaitFraction::den;
  // The actual interval used is increased, if current network performance
  // warrants waiting longer. Don't send a Kickstart packet until no NACKs
  // have been received for two network round-trip periods.
  constexpr int kLowerBoundRoundTrips = 2;
  const Clock::duration kickstart_interval = std::max(
      desired_kickstart_interval, round_trip_time_ * kLowerBoundRoundTrips);
  chosen.when = time_last_sent + kickstart_interval;

  return chosen;
}

void SenderImpl::CancelPendingFrame(FrameId frame_id, bool was_acked) {
  PendingFrameSlot& slot = get_slot_for(frame_id);
  if (!slot.is_active_for_frame(frame_id)) {
    return;  // Frame was already canceled.
  }

  // Only the flow of a frame cancelled without an ACK (i.e., by
  // CancelInFlightData()) is terminated here. Note that frames the Receiver
  // skips are reported via its checkpoint, and so are treated as ACKed. The
  // flow of an ACKed frame is intentionally left open, since Receiver-side
  // events keyed by the same RTP timestamp (e.g., "Frame.Complete.Rtp") may be
  // ordered after the ACK in a merged trace if the Sender's and Receiver's
  // clocks are not perfectly synchronized.
  const TraceId flow_id =
      GetRtpTimestampFlowId(config_.sender_ssrc, slot.frame.rtp_timestamp);
  if (was_acked) {
    TRACE_FLOW_STEP_WITH_TIME(TraceCategory::kSender, "Frame.Acked", flow_id,
                              now_());
    packet_router_->OnPayloadReceived(
        slot.frame.data.size(), rtcp_packet_arrival_time_, round_trip_time_);
  } else {
    TRACE_FLOW_END_WITH_TIME(TraceCategory::kSender, "Frame.Cancelled", flow_id,
                             now_());
  }

  in_flight_media_duration_ -= slot.media_duration;
  OSP_CHECK_GE(in_flight_media_duration_, Clock::duration::zero());
  slot.Reset();
  OSP_CHECK_GT(num_frames_in_flight_, 0);
  --num_frames_in_flight_;
  if (num_frames_in_flight_ == 0) {
    OSP_CHECK_EQ(in_flight_media_duration_, Clock::duration::zero());
  }
  if (observer_) {
    pending_cancellations_.emplace_back(frame_id);
  }
}

void SenderImpl::DispatchCancellations() {
  if (observer_) {
    for (const FrameId id : pending_cancellations_) {
      observer_->OnFrameCanceled(id);
    }
  }
  pending_cancellations_.clear();

  // At this point, there should either be no frames in flight, or the frame
  // immediately after `checkpoint_frame_id_` must be valid.
  OSP_DCHECK((num_frames_in_flight_ == 0) ||
             get_slot_for(checkpoint_frame_id_ + 1)
                 .is_active_for_frame(checkpoint_frame_id_ + 1));
}

SenderImpl::PendingFrameSlot::PendingFrameSlot() = default;
SenderImpl::PendingFrameSlot::~PendingFrameSlot() = default;

size_t SenderImpl::GetAllocatedSlotBufferBytesForTesting() const {
  size_t total_bytes = 0;
  for (const PendingFrameSlot& slot : pending_frames_) {
    total_bytes += slot.frame.owned_data_capacity_for_testing();
  }
  return total_bytes;
}

}  // namespace openscreen::cast
