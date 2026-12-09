// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/standalone_sender/performance_metrics_overlay.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <initializer_list>
#include <optional>
#include <ratio>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "cast/standalone_sender/overlay_font.rs.h"
#include "cast/streaming/message_fields.h"
#include "util/string_util.h"

namespace openscreen::cast {
namespace {

struct Rect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

constexpr int kNumHeaderLines = 6;
constexpr int kNumUtilizationBars = 3;
constexpr int kNumBarRows = kNumUtilizationBars + 1;
constexpr int kMaxCharsPerLine = 48;
constexpr int kMinFontPixelSize = 8;
constexpr int kMaxFontPixelSize = 48;
constexpr size_t kMaxSmootherSamples = 240;

// The overlay uses a semi-transparent (~80% opaque) dark monochrome backdrop
// with muted labels and bright values so live numbers stand out cleanly over
// both dark and bright video scenes.
constexpr uint8_t kNeutralChroma = 128;
constexpr uint8_t kBackgroundLuma = 16;
constexpr int kBackgroundAlphaNum = 4;
constexpr int kBackgroundAlphaDen = 5;
constexpr uint8_t kBorderLuma = 72;
constexpr uint8_t kTrackLuma = 76;
constexpr uint8_t kHeaderLuma = 248;
constexpr uint8_t kDimLabelLuma = 168;
constexpr uint8_t kValueLuma = 242;
constexpr uint8_t kNormalBarLuma = 220;
constexpr uint8_t kOverloadBarLuma = 255;
constexpr uint8_t kSyncCenterTickLuma = 245;

struct TextSpan {
  std::string_view text;
  uint8_t luma = kValueLuma;
};

uint8_t BlendSample(uint8_t bg, uint8_t fg, int alpha_num, int alpha_den) {
  return static_cast<uint8_t>((static_cast<int>(bg) * (alpha_den - alpha_num) +
                               static_cast<int>(fg) * alpha_num +
                               alpha_den / 2) /
                              alpha_den);
}

// Returns whether `plane` holds `rows` rows of `row_width` bytes, starting
// `plane.stride` bytes apart. As with the planes from GetVisiblePlanes(), the
// last row need not be followed by stride padding. Empty planes are rejected.
bool IsValidPlane(const Plane& plane, int row_width, int rows) {
  if (plane.stride < row_width || row_width <= 0 || rows <= 0) {
    return false;
  }
  const size_t required_size =
      static_cast<size_t>(plane.stride) * static_cast<size_t>(rows - 1) +
      static_cast<size_t>(row_width);
  return plane.data.size() >= required_size;
}

class YuvFrameView {
 public:
  static std::optional<YuvFrameView> Create(YuvPlanes& planes) {
    if (planes.width <= 0 || planes.height <= 0) {
      return std::nullopt;
    }
    if (!IsValidPlane(planes.y, planes.width, planes.height)) {
      return std::nullopt;
    }

    const bool has_u = !planes.u.data.empty();
    const bool has_v = !planes.v.data.empty();
    if (has_u != has_v) {
      return std::nullopt;
    }
    if (has_u) {
      const int chroma_width = (planes.width + 1) / 2;
      const int chroma_height = (planes.height + 1) / 2;
      if (!IsValidPlane(planes.u, chroma_width, chroma_height) ||
          !IsValidPlane(planes.v, chroma_width, chroma_height)) {
        return std::nullopt;
      }
    }
    return YuvFrameView(planes, has_u);
  }

  // Sets the luma of every pixel in `rect` (clipped to the frame) to `luma`.
  void FillLuma(const Rect& rect, uint8_t luma) {
    const std::optional<Rect> clipped = Clip(rect);
    if (!clipped) {
      return;
    }
    for (int py = clipped->y; py < clipped->y + clipped->height; ++py) {
      std::ranges::fill(
          y_.data.subspan(py * y_.stride + clipped->x, clipped->width), luma);
    }
  }

  // Alpha-blends `luma` over every pixel in `rect` (clipped to the frame).
  void BlendLuma(const Rect& rect, uint8_t luma, int alpha_num, int alpha_den) {
    const std::optional<Rect> clipped = Clip(rect);
    if (!clipped) {
      return;
    }
    for (int py = clipped->y; py < clipped->y + clipped->height; ++py) {
      for (uint8_t& px :
           y_.data.subspan(py * y_.stride + clipped->x, clipped->width)) {
        px = BlendSample(px, luma, alpha_num, alpha_den);
      }
    }
  }

  // Pulls every chroma sample lying entirely within `rect` (clipped to the
  // frame) toward neutral gray by `alpha_num / alpha_den`. Samples only
  // partially covered are left untouched so nothing outside `rect` is modified.
  void BlendChroma(const Rect& rect,
                   uint8_t target_chroma,
                   int alpha_num,
                   int alpha_den) {
    if (!has_chroma_) {
      return;
    }
    const std::optional<Rect> clipped = Clip(rect);
    if (!clipped) {
      return;
    }
    const int uv_x0 = (clipped->x + 1) / 2;
    const int uv_x1 = (clipped->x + clipped->width) / 2;
    const int uv_y0 = (clipped->y + 1) / 2;
    const int uv_y1 = (clipped->y + clipped->height) / 2;
    const int uv_width = uv_x1 - uv_x0;
    if (uv_width <= 0) {
      return;
    }
    for (int uv_y = uv_y0; uv_y < uv_y1; ++uv_y) {
      for (uint8_t& px : u_.data.subspan(uv_y * u_.stride + uv_x0, uv_width)) {
        px = BlendSample(px, target_chroma, alpha_num, alpha_den);
      }
      for (uint8_t& px : v_.data.subspan(uv_y * v_.stride + uv_x0, uv_width)) {
        px = BlendSample(px, target_chroma, alpha_num, alpha_den);
      }
    }
  }

  void DrawText(overlay_font::OverlayFont& font,
                std::string_view text,
                int x,
                int y,
                int pixel_size,
                uint8_t luma,
                int clip_right,
                int clip_bottom) {
    const int w = std::min(width_, clip_right);
    const int h = std::min(height_, clip_bottom);
    if (w <= 0 || h <= 0) {
      return;
    }
    font.draw_text_luma(rust::Str(text.data(), text.size()), x, y,
                        static_cast<uint32_t>(std::max(1, pixel_size)), luma,
                        rust::Slice<uint8_t>(y_.data.data(), y_.data.size()),
                        static_cast<size_t>(y_.stride), static_cast<size_t>(w),
                        static_cast<size_t>(h));
  }

 private:
  YuvFrameView(YuvPlanes& planes, bool has_chroma)
      : y_(planes.y),
        u_(planes.u),
        v_(planes.v),
        width_(planes.width),
        height_(planes.height),
        has_chroma_(has_chroma) {}

  std::optional<Rect> Clip(const Rect& rect) const {
    const int x0 = std::clamp(rect.x, 0, width_);
    const int y0 = std::clamp(rect.y, 0, height_);
    const int x1 = std::clamp(rect.x + rect.width, 0, width_);
    const int y1 = std::clamp(rect.y + rect.height, 0, height_);
    if (x1 <= x0 || y1 <= y0) {
      return std::nullopt;
    }
    return Rect{.x = x0, .y = y0, .width = x1 - x0, .height = y1 - y0};
  }

  Plane y_;
  Plane u_;
  Plane v_;
  int width_;
  int height_;
  bool has_chroma_;
};

std::string GetCodecName(VideoCodec codec) {
  return AsciiStrToUpper(CodecToString(codec));
}

std::string GetCodecName(AudioCodec codec) {
  // The sender reports kNotSpecified when streaming without audio, whose
  // canonical name ("REMOTE_AUDIO") would be misleading here.
  if (codec == AudioCodec::kNotSpecified) {
    return "None";
  }
  std::string name = CodecToString(codec);
  if (!name.empty()) {
    name[0] =
        static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
  }
  return name;
}

// Formats as MM:SS.t, or H:MM:SS.t once the stream exceeds an hour.
std::string FormatTimecode(Clock::duration duration) {
  const int64_t total_tenths = std::max<int64_t>(
      0, std::chrono::duration_cast<std::chrono::duration<int64_t, std::deci>>(
             duration)
             .count());
  const int64_t tenths = total_tenths % 10;
  const int64_t total_seconds = total_tenths / 10;
  const int64_t seconds = total_seconds % 60;
  const int64_t minutes = (total_seconds / 60) % 60;
  const int64_t hours = total_seconds / 3600;
  if (hours > 0) {
    return std::format("{}:{:02d}:{:02d}.{}", hours, minutes, seconds, tenths);
  }
  return std::format("{:02d}:{:02d}.{}", minutes, seconds, tenths);
}

int64_t ToMilliseconds(Clock::duration duration) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(duration)
      .count();
}

// Formats as e.g. "412ms", or "--" if unknown.
std::string FormatLatency(std::optional<Clock::duration> latency) {
  if (!latency) {
    return "--";
  }
  return std::format("{}ms", ToMilliseconds(*latency));
}

// Formats as e.g. "4.2ms", preserving tenths of a millisecond for sub-frame
// queueing/network delays, or "--" if unknown.
std::string FormatSubMsLatency(std::optional<Clock::duration> latency) {
  if (!latency) {
    return "--";
  }
  const double ms = std::chrono::duration<double, std::milli>(*latency).count();
  if (!std::isfinite(ms) || ms < 0.0) {
    return "--";
  }
  return std::format("{:.1f}ms", ms);
}

// Replaces non-finite values (e.g., from a zero-duration or zero-target-size
// frame) with zero.
double FiniteOrZero(double value) {
  return std::isfinite(value) ? value : 0.0;
}

int HeaderLineAdvance(const PerformanceOverlayLayout& layout) {
  return layout.line_height + std::max(1, layout.font_pixel_size / 8);
}

int LabelToBarGap(const PerformanceOverlayLayout& layout) {
  return std::max(1, layout.font_pixel_size / 8);
}

void DrawStyledLine(YuvFrameView& frame,
                    overlay_font::OverlayFont& font,
                    const PerformanceOverlayLayout& layout,
                    std::initializer_list<TextSpan> spans,
                    int x,
                    int y) {
  const int clip_right = layout.margin + layout.box_width - layout.padding;
  const int clip_bottom = layout.margin + layout.box_height - layout.padding;
  size_t remaining =
      static_cast<size_t>(std::max(0, layout.max_chars_per_line));
  int pen_x = x;
  for (const TextSpan& span : spans) {
    if (remaining == 0) {
      break;
    }
    if (span.text.empty()) {
      continue;
    }
    const std::string_view visible = span.text.substr(0, remaining);
    frame.DrawText(font, visible, pen_x, y, layout.font_pixel_size, span.luma,
                   clip_right, clip_bottom);
    pen_x += static_cast<int>(visible.size()) * layout.cell_width;
    remaining -= visible.size();
  }
}

void DrawHudBox(YuvFrameView& frame, const Rect& box) {
  frame.BlendLuma(box, kBackgroundLuma, kBackgroundAlphaNum,
                  kBackgroundAlphaDen);
  frame.BlendChroma(box, kNeutralChroma, kBackgroundAlphaNum,
                    kBackgroundAlphaDen);

  frame.FillLuma(Rect{.x = box.x, .y = box.y, .width = box.width, .height = 1},
                 kBorderLuma);
  frame.FillLuma(Rect{.x = box.x,
                      .y = box.y + box.height - 1,
                      .width = box.width,
                      .height = 1},
                 kBorderLuma);
  frame.FillLuma(Rect{.x = box.x, .y = box.y, .width = 1, .height = box.height},
                 kBorderLuma);
  frame.FillLuma(Rect{.x = box.x + box.width - 1,
                      .y = box.y,
                      .width = 1,
                      .height = box.height},
                 kBorderLuma);
}

void DrawUtilizationBar(YuvFrameView& frame,
                        const Rect& track,
                        double utilization) {
  frame.FillLuma(track, kTrackLuma);

  const int fill_width = static_cast<int>(
      std::round(std::clamp(utilization, 0.0, 1.0) * track.width));
  if (fill_width > 0) {
    frame.FillLuma(Rect{.x = track.x,
                        .y = track.y,
                        .width = fill_width,
                        .height = track.height},
                   utilization > 1.0 ? kOverloadBarLuma : kNormalBarLuma);
  }
}

std::string FormatResolution(const PerformanceOverlayMetrics& metrics,
                             int frame_width,
                             int frame_height) {
  if (metrics.source_width > 0 && metrics.source_height > 0 &&
      (metrics.source_width != frame_width ||
       metrics.source_height != frame_height)) {
    return std::format("{}x{}->{}x{}", metrics.source_width,
                       metrics.source_height, frame_width, frame_height);
  }
  return std::format("{}x{}", frame_width, frame_height);
}

void DrawDiagnosticHeaders(YuvFrameView& frame,
                           overlay_font::OverlayFont& font,
                           const PerformanceOverlayLayout& layout,
                           const PerformanceOverlayMetrics& metrics,
                           int frame_width,
                           int frame_height,
                           int x,
                           int y) {
  const int advance = HeaderLineAdvance(layout);

  // Line 1: Codec, resolution (or src->dst), FPS, frame ID, remoting badge.
  const std::string codec = GetCodecName(metrics.video_codec);
  const std::string res = FormatResolution(metrics, frame_width, frame_height);
  const std::string fps = std::format(
      "{}fps", static_cast<int>(std::round(FiniteOrZero(metrics.fps))));
  const std::string frame_id =
      metrics.frame_id.is_null()
          ? std::string{}
          : std::format("  #{}", metrics.frame_id.value());
  const std::string_view mode = metrics.is_remoting ? "  REMOTING" : "";
  DrawStyledLine(frame, font, layout,
                 {{codec, kHeaderLuma},
                  {"  ", kDimLabelLuma},
                  {res, kHeaderLuma},
                  {"  ", kDimLabelLuma},
                  {fps, kHeaderLuma},
                  {frame_id, kDimLabelLuma},
                  {mode, kOverloadBarLuma}},
                 x, y);
  y += advance;

  // Line 2: Audio codec/bitrate, stream timecode, encoder drops.
  std::string audio = GetCodecName(metrics.audio_codec);
  if (metrics.audio_codec != AudioCodec::kNotSpecified &&
      metrics.audio_bitrate_bps > 0) {
    audio += std::format(" {}k", metrics.audio_bitrate_bps / 1000);
  }
  const std::string timecode = FormatTimecode(metrics.stream_timecode);
  const std::string drops = std::format("{}", metrics.dropped_frames);
  DrawStyledLine(
      frame, font, layout,
      {{"Audio: ", kDimLabelLuma},
       {audio, kValueLuma},
       {"  Time: ", kDimLabelLuma},
       {timecode, kValueLuma},
       {"  Drops: ", kDimLabelLuma},
       {drops, metrics.dropped_frames > 0 ? kOverloadBarLuma : kValueLuma}},
      x, y);
  y += advance;

  // Line 3: Target bitrate, estimated network bandwidth, quantizer, RTT.
  const std::string bitrate =
      std::format("{}k", std::max(0, metrics.target_bitrate_bps) / 1000);
  const std::string bw_val =
      metrics.estimated_bandwidth_bps > 0
          ? std::format("{}k", metrics.estimated_bandwidth_bps / 1000)
          : std::string{};
  const std::string q_val = std::format("{}", metrics.quantizer);
  const std::string rtt_val = std::format("{}ms", ToMilliseconds(metrics.rtt));
  DrawStyledLine(frame, font, layout,
                 {{"Bitrate: ", kDimLabelLuma},
                  {bitrate, kValueLuma},
                  {bw_val.empty() ? "" : " (BW ", kDimLabelLuma},
                  {bw_val, kValueLuma},
                  {bw_val.empty() ? "" : ")", kDimLabelLuma},
                  {"  Q: ", kDimLabelLuma},
                  {q_val, kValueLuma},
                  {"  RTT: ", kDimLabelLuma},
                  {rtt_val, kValueLuma}},
                 x, y);
  y += advance;

  // Line 4: In-flight media duration vs cap/target playout delay, frame count.
  const int64_t in_flight_ms = ToMilliseconds(metrics.in_flight_duration);
  const int64_t max_ms = ToMilliseconds(metrics.max_in_flight_duration);
  const int64_t target_ms = ToMilliseconds(metrics.target_playout_delay);
  const bool show_target_paren =
      max_ms > 0 && max_ms != target_ms && target_ms > 0;
  const int64_t ceiling_ms = max_ms > 0 ? max_ms : target_ms;
  const std::string buf_val = std::format("{}/{}ms", in_flight_ms, ceiling_ms);
  const std::string tgt_paren =
      show_target_paren ? std::format(" ({}ms)", target_ms) : std::string{};
  const std::string in_flight_val = std::format("{}", metrics.in_flight_frames);
  DrawStyledLine(frame, font, layout,
                 {{"Buffer: ", kDimLabelLuma},
                  {buf_val, kValueLuma},
                  {tgt_paren, kDimLabelLuma},
                  {"  In-flight: ", kDimLabelLuma},
                  {in_flight_val, kValueLuma}},
                 x, y);
  y += advance;

  // Line 5: Recent queueing/network latency breakdown and windowed NACK %.
  const std::string queue_val =
      FormatSubMsLatency(metrics.video_queueing_latency);
  const std::string net_val = FormatSubMsLatency(metrics.video_network_latency);
  std::string nack_val = "--";
  bool nack_elevated = false;
  if (metrics.retransmit_rate_percent.has_value()) {
    const double nack_pct =
        std::max(0.0, FiniteOrZero(*metrics.retransmit_rate_percent));
    nack_val = std::format("{:.1f}%", nack_pct);
    nack_elevated = nack_pct >= 2.0;
  }
  DrawStyledLine(frame, font, layout,
                 {{"Latency: Queue ", kDimLabelLuma},
                  {queue_val, kValueLuma},
                  {"  Net ", kDimLabelLuma},
                  {net_val, kValueLuma},
                  {"  NACK ", kDimLabelLuma},
                  {nack_val, nack_elevated ? kOverloadBarLuma : kValueLuma}},
                 x, y);
  y += advance;

  // Line 6: Recent end-to-end latency for video/audio and cumulative late
  // frames.
  const std::string v_e2e = FormatLatency(metrics.video_e2e_latency);
  const std::string a_e2e = FormatLatency(metrics.audio_e2e_latency);
  const std::string late_val = std::format("{}", metrics.late_video_frames);
  DrawStyledLine(frame, font, layout,
                 {{"E2E: V ", kDimLabelLuma},
                  {v_e2e, kValueLuma},
                  {"  A ", kDimLabelLuma},
                  {a_e2e, kValueLuma},
                  {"  Late: ", kDimLabelLuma},
                  {late_val, metrics.late_video_frames > 0 ? kOverloadBarLuma
                                                           : kValueLuma}},
                 x, y);
}

void DrawUtilizationMetrics(YuvFrameView& frame,
                            overlay_font::OverlayFont& font,
                            const PerformanceOverlayLayout& layout,
                            const PerformanceOverlayMetrics& metrics,
                            int x) {
  const double time_util = FiniteOrZero(metrics.time_utilization);
  const double space_util = FiniteOrZero(metrics.space_utilization);
  const double entropy_util = FiniteOrZero(metrics.entropy_utilization);

  const std::string encode_pct =
      std::format("{}%", static_cast<int>(std::round(time_util * 100.0)));
  std::string encode_detail;
  if (metrics.encode_wall_time > Clock::duration::zero()) {
    const double encode_ms =
        std::chrono::duration<double, std::milli>(metrics.encode_wall_time)
            .count();
    encode_detail = std::format(" ({:.1f}ms)", encode_ms);
  }

  const std::string size_pct =
      std::format("{}%", static_cast<int>(std::round(space_util * 100.0)));
  std::string size_detail;
  if (metrics.encoded_frame_bytes > 0) {
    size_detail =
        std::format(" ({:.1f}KB)",
                    static_cast<double>(metrics.encoded_frame_bytes) / 1024.0);
  }

  const std::string complexity_pct =
      std::format("{}%", static_cast<int>(std::round(entropy_util * 100.0)));

  struct BarSpec {
    std::string_view label;
    std::string_view value;
    std::string_view detail;
    double utilization;
  };
  const std::array<BarSpec, kNumUtilizationBars> bars = {{
      {"Encode Time: ", encode_pct, encode_detail, time_util},
      {"Frame Size: ", size_pct, size_detail, space_util},
      {"Complexity: ", complexity_pct, "", entropy_util},
  }};

  const int label_offset = layout.line_height + LabelToBarGap(layout);
  int bar_y = layout.first_bar_y;
  for (const BarSpec& bar : bars) {
    const uint8_t value_luma =
        bar.utilization > 1.0 ? kOverloadBarLuma : kValueLuma;
    DrawStyledLine(frame, font, layout,
                   {{bar.label, kDimLabelLuma},
                    {bar.value, value_luma},
                    {bar.detail, kDimLabelLuma}},
                   x, bar_y - label_offset);
    DrawUtilizationBar(frame,
                       Rect{.x = x,
                            .y = bar_y,
                            .width = layout.bar_width,
                            .height = layout.bar_height},
                       bar.utilization);
    bar_y += layout.bar_pitch;
  }
}

// Returns how far ahead of the video the audio is played out, relative to
// their capture times (negative if the audio lags), or nullopt if either
// stream's latency is unknown.
std::optional<Clock::duration> ComputeAudioLead(
    const PerformanceOverlayMetrics& metrics) {
  if (!metrics.video_e2e_latency || !metrics.audio_e2e_latency) {
    return std::nullopt;
  }
  return *metrics.video_e2e_latency - *metrics.audio_e2e_latency;
}

bool IsDetectableAudioSkew(std::optional<Clock::duration> audio_lead) {
  if (!audio_lead) {
    return false;
  }
  return *audio_lead > kMaxUndetectableAudioLead ||
         *audio_lead < -kMaxUndetectableAudioLag;
}

std::string FormatSyncValue(std::optional<Clock::duration> audio_lead) {
  if (!audio_lead) {
    return "--";
  }
  const int64_t lead_ms = ToMilliseconds(*audio_lead);
  if (lead_ms > 0) {
    return std::format("Audio leads {}ms", lead_ms);
  }
  if (lead_ms < 0) {
    return std::format("Audio lags {}ms", -lead_ms);
  }
  return "0ms";
}

// Draws a meter centered on zero skew, filled from the center toward the left
// if the audio leads or toward the right if it lags. Skew that viewers can
// detect is highlighted.
void DrawSyncMeter(YuvFrameView& frame,
                   const PerformanceOverlayLayout& layout,
                   const Rect& track,
                   std::optional<Clock::duration> audio_lead) {
  frame.FillLuma(track, kTrackLuma);

  const int half_width = track.width / 2;
  const int center_x = track.x + half_width;
  if (audio_lead) {
    const double position =
        std::clamp(-(std::chrono::duration<double>(*audio_lead) /
                     std::chrono::duration<double>(kSyncMeterRange)),
                   -1.0, 1.0);
    const int offset = static_cast<int>(std::round(position * half_width));
    if (offset != 0) {
      frame.FillLuma(Rect{.x = std::min(center_x, center_x + offset),
                          .y = track.y,
                          .width = std::abs(offset),
                          .height = track.height},
                     IsDetectableAudioSkew(audio_lead) ? kOverloadBarLuma
                                                       : kNormalBarLuma);
    }
  }

  // The center tick marks zero skew. It extends below the track so that it
  // remains visible when the fill is adjacent to it. It doesn't extend above,
  // where it would touch the label.
  const int tick_width = std::max(2, layout.font_pixel_size / 8);
  frame.FillLuma(Rect{.x = center_x - tick_width / 2,
                      .y = track.y,
                      .width = tick_width,
                      .height = track.height + layout.sync_tick_overhang},
                 kSyncCenterTickLuma);
}

void DrawSyncMetrics(YuvFrameView& frame,
                     overlay_font::OverlayFont& font,
                     const PerformanceOverlayLayout& layout,
                     const PerformanceOverlayMetrics& metrics,
                     int x) {
  const std::optional<Clock::duration> audio_lead = ComputeAudioLead(metrics);
  const int label_offset = layout.line_height + LabelToBarGap(layout);
  const std::string sync_val = FormatSyncValue(audio_lead);
  DrawStyledLine(
      frame, font, layout,
      {{"A/V Sync: ", kDimLabelLuma},
       {sync_val,
        IsDetectableAudioSkew(audio_lead) ? kOverloadBarLuma : kValueLuma}},
      x, layout.sync_meter_y - label_offset);
  DrawSyncMeter(frame, layout,
                Rect{.x = x,
                     .y = layout.sync_meter_y,
                     .width = layout.bar_width,
                     .height = layout.bar_height},
                audio_lead);
}

}  // namespace

struct PerformanceMetricsOverlay::FontState {
  explicit FontState(rust::Box<overlay_font::OverlayFont> f)
      : font(std::move(f)) {}

  rust::Box<overlay_font::OverlayFont> font;
};

PerformanceMetricsOverlay::PerformanceMetricsOverlay()
    : PerformanceMetricsOverlay(std::string_view{}) {}

PerformanceMetricsOverlay::PerformanceMetricsOverlay(std::string_view font_path)
    : font_state_(std::make_unique<FontState>(
          overlay_font::create_system_font(rust::Slice<const uint8_t>(
              reinterpret_cast<const uint8_t*>(font_path.data()),
              font_path.size())))) {}

// static
PerformanceMetricsOverlay
PerformanceMetricsOverlay::CreateWithBitmapFallback() {
  return PerformanceMetricsOverlay(
      std::make_unique<FontState>(overlay_font::create_bitmap_fallback_font()));
}

PerformanceMetricsOverlay::PerformanceMetricsOverlay(
    std::unique_ptr<FontState> font_state)
    : font_state_(std::move(font_state)) {}

PerformanceMetricsOverlay::~PerformanceMetricsOverlay() = default;
PerformanceMetricsOverlay::PerformanceMetricsOverlay(
    PerformanceMetricsOverlay&&) noexcept = default;
PerformanceMetricsOverlay& PerformanceMetricsOverlay::operator=(
    PerformanceMetricsOverlay&&) noexcept = default;

bool PerformanceMetricsOverlay::is_using_truetype() const {
  return font_state_->font->is_using_truetype();
}

PerformanceOverlayLayout PerformanceMetricsOverlay::ComputeLayout(
    int frame_width,
    int frame_height) const {
  const int ref_width = std::min(frame_width, frame_height * 16 / 9);
  const int font_px =
      std::clamp(ref_width / 104, kMinFontPixelSize, kMaxFontPixelSize);
  const overlay_font::TextMetrics cell =
      font_state_->font->measure_cell(static_cast<uint32_t>(font_px));
  const int cell_width = std::max(1, static_cast<int>(cell.cell_width));
  const int line_height = std::max(1, static_cast<int>(cell.line_height));

  // Keep box position and dimensions even so box edges land on 2x2 chroma
  // sample boundaries.
  const int margin = std::max(6, (font_px * 2 / 3) & ~1);
  const int padding = std::max(4, (font_px / 2) & ~1);
  const int bar_width = ((kMaxCharsPerLine * cell_width) + 1) & ~1;
  const int box_width = bar_width + 2 * padding;
  const int bar_height = std::max(3, font_px / 3);

  const int header_advance = line_height + std::max(1, font_px / 8);
  const int section_gap = std::max(3, font_px / 3);
  const int label_to_bar_gap = std::max(1, font_px / 8);
  const int row_gap = std::max(3, font_px / 3);
  const int bar_pitch = line_height + label_to_bar_gap + bar_height + row_gap;
  const int first_bar_y = margin + padding + kNumHeaderLines * header_advance +
                          section_gap + line_height + label_to_bar_gap;
  const int sync_meter_y = first_bar_y + kNumUtilizationBars * bar_pitch;
  const int sync_tick_overhang = std::max(2, font_px / 6);
  const int raw_box_height = (first_bar_y - margin) +
                             (kNumBarRows - 1) * bar_pitch + bar_height +
                             sync_tick_overhang + padding;
  const int box_height = (raw_box_height + 1) & ~1;

  return PerformanceOverlayLayout{
      .font_pixel_size = font_px,
      .cell_width = cell_width,
      .line_height = line_height,
      .margin = margin,
      .padding = padding,
      .box_width = box_width,
      .box_height = box_height,
      .bar_width = bar_width,
      .bar_height = bar_height,
      .first_bar_y = first_bar_y,
      .bar_pitch = bar_pitch,
      .sync_meter_y = sync_meter_y,
      .sync_tick_overhang = sync_tick_overhang,
      .max_chars_per_line = kMaxCharsPerLine,
  };
}

void PerformanceMetricsOverlay::Draw(const PerformanceOverlayMetrics& metrics,
                                     YuvPlanes& planes) {
  const int frame_width = planes.width;
  const int frame_height = planes.height;
  const PerformanceOverlayLayout layout =
      ComputeLayout(frame_width, frame_height);
  const Rect box{.x = layout.margin,
                 .y = layout.margin,
                 .width = layout.box_width,
                 .height = layout.box_height};
  if (box.x + box.width > frame_width || box.y + box.height > frame_height) {
    return;
  }

  std::optional<YuvFrameView> frame_view = YuvFrameView::Create(planes);
  if (!frame_view) {
    return;
  }

  DrawHudBox(*frame_view, box);
  const int content_x = layout.margin + layout.padding;
  const int content_y = layout.margin + layout.padding;
  DrawDiagnosticHeaders(*frame_view, *font_state_->font, layout, metrics,
                        frame_width, frame_height, content_x, content_y);
  DrawUtilizationMetrics(*frame_view, *font_state_->font, layout, metrics,
                         content_x);
  DrawSyncMetrics(*frame_view, *font_state_->font, layout, metrics, content_x);
}

namespace {

bool HasStructuralChange(const PerformanceOverlayMetrics& prev,
                         const PerformanceOverlayMetrics& next) {
  return prev.video_codec != next.video_codec ||
         prev.audio_codec != next.audio_codec ||
         prev.is_remoting != next.is_remoting ||
         prev.source_width != next.source_width ||
         prev.source_height != next.source_height;
}

PerformanceMetricsSmoother::Config ClampConfig(
    PerformanceMetricsSmoother::Config config) {
  config.smoothing_window =
      std::max(Clock::duration::zero(), config.smoothing_window);
  config.refresh_interval =
      std::max(Clock::duration::zero(), config.refresh_interval);
  return config;
}

}  // namespace

PerformanceMetricsSmoother::PerformanceMetricsSmoother()
    : PerformanceMetricsSmoother(Config{}) {}

PerformanceMetricsSmoother::PerformanceMetricsSmoother(Config config)
    : config_(ClampConfig(config)) {}

const PerformanceOverlayMetrics& PerformanceMetricsSmoother::Update(
    Clock::time_point now,
    const PerformanceOverlayMetrics& sample) {
  if (!samples_.empty() && now < samples_.back().timestamp) {
    samples_.clear();
  }
  if (config_.smoothing_window == Clock::duration::zero()) {
    samples_.clear();
  } else {
    const Clock::time_point cutoff = now - config_.smoothing_window;
    while (!samples_.empty() && samples_.front().timestamp < cutoff) {
      samples_.pop_front();
    }
  }
  while (samples_.size() >= kMaxSmootherSamples) {
    samples_.pop_front();
  }

  samples_.push_back(TimedSample{
      .timestamp = now,
      .fps = FiniteOrZero(sample.fps),
      .quantizer = sample.quantizer,
      .rtt = sample.rtt,
      .in_flight_frames = sample.in_flight_frames,
      .in_flight_duration = sample.in_flight_duration,
      .encode_wall_time = sample.encode_wall_time,
      .encoded_frame_bytes = sample.encoded_frame_bytes,
      .time_utilization = FiniteOrZero(sample.time_utilization),
      .space_utilization = FiniteOrZero(sample.space_utilization),
      .entropy_utilization = FiniteOrZero(sample.entropy_utilization),
  });

  const bool should_refresh =
      !displayed_.has_value() || !last_refresh_time_.has_value() ||
      now < *last_refresh_time_ ||
      (now - *last_refresh_time_) >= config_.refresh_interval ||
      HasStructuralChange(*displayed_, sample);
  if (should_refresh) {
    RefreshSnapshot(now, sample);
  }
  return *displayed_;
}

void PerformanceMetricsSmoother::RefreshSnapshot(
    Clock::time_point now,
    const PerformanceOverlayMetrics& latest) {
  PerformanceOverlayMetrics smoothed = latest;
  const double count = static_cast<double>(samples_.size());
  double sum_fps = 0.0;
  double sum_quantizer = 0.0;
  double sum_rtt_ticks = 0.0;
  double sum_in_flight_frames = 0.0;
  double sum_in_flight_duration_ticks = 0.0;
  double sum_encode_wall_ticks = 0.0;
  double sum_encoded_bytes = 0.0;
  double sum_time_util = 0.0;
  double sum_space_util = 0.0;
  double sum_entropy_util = 0.0;

  for (const TimedSample& entry : samples_) {
    sum_fps += entry.fps;
    sum_quantizer += static_cast<double>(entry.quantizer);
    sum_rtt_ticks += static_cast<double>(entry.rtt.count());
    sum_in_flight_frames += static_cast<double>(entry.in_flight_frames);
    sum_in_flight_duration_ticks +=
        static_cast<double>(entry.in_flight_duration.count());
    sum_encode_wall_ticks +=
        static_cast<double>(entry.encode_wall_time.count());
    sum_encoded_bytes += static_cast<double>(entry.encoded_frame_bytes);
    sum_time_util += entry.time_utilization;
    sum_space_util += entry.space_utilization;
    sum_entropy_util += entry.entropy_utilization;
  }

  smoothed.fps = sum_fps / count;
  smoothed.quantizer = static_cast<int>(std::llround(sum_quantizer / count));
  smoothed.rtt = Clock::duration(std::llround(sum_rtt_ticks / count));
  smoothed.in_flight_frames = static_cast<size_t>(std::max<int64_t>(
      0, static_cast<int64_t>(std::llround(sum_in_flight_frames / count))));
  smoothed.in_flight_duration =
      Clock::duration(std::llround(sum_in_flight_duration_ticks / count));
  smoothed.encode_wall_time =
      Clock::duration(std::llround(sum_encode_wall_ticks / count));
  smoothed.encoded_frame_bytes =
      static_cast<int>(std::llround(sum_encoded_bytes / count));
  smoothed.time_utilization = sum_time_util / count;
  smoothed.space_utilization = sum_space_util / count;
  smoothed.entropy_utilization = sum_entropy_util / count;

  displayed_ = smoothed;
  last_refresh_time_ = now;
}

}  // namespace openscreen::cast
