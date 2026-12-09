// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_STANDALONE_SENDER_PERFORMANCE_METRICS_OVERLAY_H_
#define CAST_STANDALONE_SENDER_PERFORMANCE_METRICS_OVERLAY_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string_view>

#include "cast/standalone_sender/yuv_planes.h"
#include "cast/streaming/public/constants.h"
#include "cast/streaming/public/frame_id.h"
#include "platform/api/time.h"

namespace openscreen::cast {

// Encoder-agnostic diagnostic telemetry rendered by PerformanceMetricsOverlay.
struct PerformanceOverlayMetrics {
  VideoCodec video_codec = VideoCodec::kVp8;
  AudioCodec audio_codec = AudioCodec::kOpus;
  int audio_bitrate_bps = 0;
  bool is_remoting = false;

  // Source resolution before any downscaling. When positive and different from
  // the encoded frame size, the overlay shows "src->dst".
  int source_width = 0;
  int source_height = 0;

  FrameId frame_id;
  double fps = 0.0;
  Clock::duration stream_timecode = Clock::duration::zero();

  int target_bitrate_bps = 0;
  int estimated_bandwidth_bps = 0;
  int quantizer = 0;

  Clock::duration rtt = Clock::duration::zero();
  size_t in_flight_frames = 0;
  Clock::duration in_flight_duration = Clock::duration::zero();
  Clock::duration max_in_flight_duration = Clock::duration::zero();
  Clock::duration target_playout_delay = Clock::duration::zero();
  uint64_t dropped_frames = 0;

  // Receiver feedback metrics from SenderStats. Latencies and retransmit rate
  // are unset before receiver reports or packet transmissions arrive; A/V sync
  // is shown only when both end-to-end latencies are known.
  std::optional<Clock::duration> video_queueing_latency;
  std::optional<Clock::duration> video_network_latency;
  std::optional<Clock::duration> video_e2e_latency;
  std::optional<Clock::duration> audio_e2e_latency;
  uint64_t late_video_frames = 0;
  std::optional<double> retransmit_rate_percent;

  Clock::duration encode_wall_time = Clock::duration::zero();
  int encoded_frame_bytes = 0;
  double time_utilization = 0.0;
  double space_utilization = 0.0;
  double entropy_utilization = 0.0;
};

// Pixel geometry of the overlay for a given frame size. Exposed so that tests
// can locate overlay elements without duplicating layout constants.
struct PerformanceOverlayLayout {
  int font_pixel_size = 0;
  int cell_width = 0;
  int line_height = 0;

  // The overlay box is anchored `margin` pixels from the top-left corner.
  int margin = 0;
  int padding = 0;
  int box_width = 0;
  int box_height = 0;

  // Utilization bars.
  int bar_width = 0;
  int bar_height = 0;
  int first_bar_y = 0;
  int bar_pitch = 0;

  // The A/V sync meter shares the bars' width, height, and x position. Its
  // center tick extends `sync_tick_overhang` pixels below the meter.
  int sync_meter_y = 0;
  int sync_tick_overhang = 0;

  // Text lines longer than this are truncated so they stay inside the box.
  int max_chars_per_line = 0;
};

// The A/V sync meter spans this much skew on either side of its center: audio
// leading video is drawn left of center, and audio lagging video to the right.
inline constexpr std::chrono::milliseconds kSyncMeterRange{200};

// The A/V skew beyond which viewers can detect the error, per ITU-R BT.1359-1.
// Skew beyond these thresholds is highlighted on the A/V sync meter.
inline constexpr std::chrono::milliseconds kMaxUndetectableAudioLead{45};
inline constexpr std::chrono::milliseconds kMaxUndetectableAudioLag{125};

// Renders a real-time diagnostic performance HUD onto the top-left corner of
// YUV frames (YUV420P or luma-only when U/V planes are empty). Uses a system
// monospace font via Rust/skrifa with a built-in 5x7 ASCII bitmap fallback,
// caching rasterized glyphs across frames.
class PerformanceMetricsOverlay {
 public:
  // Probes standard system monospace fonts and falls back to the built-in 5x7
  // ASCII bitmap font if none is found.
  PerformanceMetricsOverlay();

  // Tries `font_path` first (if non-empty), then system monospace fonts, then
  // the built-in 5x7 bitmap fallback.
  explicit PerformanceMetricsOverlay(std::string_view font_path);

  // Uses the built-in 5x7 bitmap fallback directly for deterministic testing.
  static PerformanceMetricsOverlay CreateWithBitmapFallback();

  ~PerformanceMetricsOverlay();
  PerformanceMetricsOverlay(PerformanceMetricsOverlay&&) noexcept;
  PerformanceMetricsOverlay& operator=(PerformanceMetricsOverlay&&) noexcept;

  bool is_using_truetype() const;

  // Returns the overlay layout for a frame of the given visible dimensions.
  PerformanceOverlayLayout ComputeLayout(int frame_width,
                                         int frame_height) const;

  // Draws the HUD onto `planes` in-place. If the frame is too small or `planes`
  // is invalid (e.g., stride narrower than width or plane too small), no pixels
  // are modified.
  void Draw(const PerformanceOverlayMetrics& metrics, YuvPlanes& planes);

 private:
  struct FontState;
  explicit PerformanceMetricsOverlay(std::unique_ptr<FontState> font_state);

  std::unique_ptr<FontState> font_state_;
};

// Smooths high-frequency per-frame overlay metrics over a rolling time window
// and holds the displayed snapshot steady between refresh intervals so live
// numbers and utilization bars remain readable during playback.
class PerformanceMetricsSmoother {
 public:
  struct Config {
    Clock::duration smoothing_window = std::chrono::seconds(1);
    Clock::duration refresh_interval = std::chrono::milliseconds(500);
  };

  PerformanceMetricsSmoother();
  explicit PerformanceMetricsSmoother(Config config);

  // Records `sample` at `now` and returns the smoothed metrics snapshot to
  // draw. The displayed snapshot updates immediately on the first call, on
  // structural stream changes (codec, mode, or source resolution), and
  // whenever `refresh_interval` has elapsed since the previous refresh.
  const PerformanceOverlayMetrics& Update(
      Clock::time_point now,
      const PerformanceOverlayMetrics& sample);

 private:
  struct TimedSample {
    Clock::time_point timestamp;
    double fps = 0.0;
    int quantizer = 0;
    Clock::duration rtt = Clock::duration::zero();
    size_t in_flight_frames = 0;
    Clock::duration in_flight_duration = Clock::duration::zero();
    Clock::duration encode_wall_time = Clock::duration::zero();
    int encoded_frame_bytes = 0;
    double time_utilization = 0.0;
    double space_utilization = 0.0;
    double entropy_utilization = 0.0;
  };

  void RefreshSnapshot(Clock::time_point now,
                       const PerformanceOverlayMetrics& latest);

  const Config config_;
  std::deque<TimedSample> samples_;
  std::optional<Clock::time_point> last_refresh_time_;
  std::optional<PerformanceOverlayMetrics> displayed_;
};

}  // namespace openscreen::cast

#endif  // CAST_STANDALONE_SENDER_PERFORMANCE_METRICS_OVERLAY_H_
