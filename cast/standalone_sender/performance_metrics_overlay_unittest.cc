// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/standalone_sender/performance_metrics_overlay.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "gtest/gtest.h"

namespace openscreen::cast {
namespace {

constexpr uint8_t kBackgroundLuma = 16;
constexpr int kBackgroundAlphaNum = 4;
constexpr int kBackgroundAlphaDen = 5;
constexpr uint8_t kBorderLuma = 72;
constexpr uint8_t kTrackLuma = 76;
constexpr uint8_t kNormalBarLuma = 220;
constexpr uint8_t kOverloadBarLuma = 255;
constexpr uint8_t kSyncCenterTickLuma = 245;
constexpr uint8_t kNeutralChroma = 128;

constexpr uint8_t BlendExpected(uint8_t bg, uint8_t fg) {
  return static_cast<uint8_t>(
      (static_cast<int>(bg) * (kBackgroundAlphaDen - kBackgroundAlphaNum) +
       static_cast<int>(fg) * kBackgroundAlphaNum + kBackgroundAlphaDen / 2) /
      kBackgroundAlphaDen);
}

// Returns a view of the `cols` x `rows` area of `storage` whose top-left byte
// is at (`left`, `top`), ending at the area's last byte.
Plane MakePlane(std::vector<uint8_t>& storage,
                int stride,
                int left,
                int top,
                int cols,
                int rows) {
  return Plane{std::span<uint8_t>(storage).subspan(
                   static_cast<size_t>(top * stride + left),
                   static_cast<size_t>(stride * (rows - 1) + cols)),
               stride};
}

// A `width` x `height` YUV420P image whose pixels are all `initial_val`.
struct TestYuvFrame {
  TestYuvFrame(int w, int h, uint8_t initial_val = 0)
      : width(w),
        height(h),
        y_plane(w * h, initial_val),
        u_plane((w / 2) * (h / 2), initial_val),
        v_plane((w / 2) * (h / 2), initial_val) {}

  YuvPlanes planes(int x, int y, int visible_width, int visible_height) {
    return YuvPlanes{
        .width = visible_width,
        .height = visible_height,
        .y = MakePlane(y_plane, width, x, y, visible_width, visible_height),
        .u = MakePlane(u_plane, width / 2, x / 2, y / 2, visible_width / 2,
                       visible_height / 2),
        .v = MakePlane(v_plane, width / 2, x / 2, y / 2, visible_width / 2,
                       visible_height / 2)};
  }
  YuvPlanes planes() { return planes(0, 0, width, height); }

  uint8_t luma(int x, int y) const { return y_plane[y * width + x]; }
  uint8_t u(int x, int y) const {
    return u_plane[(y / 2) * (width / 2) + x / 2];
  }
  uint8_t v(int x, int y) const {
    return v_plane[(y / 2) * (width / 2) + x / 2];
  }

  int width;
  int height;
  std::vector<uint8_t> y_plane;
  std::vector<uint8_t> u_plane;
  std::vector<uint8_t> v_plane;
};

PerformanceOverlayMetrics MakeMetrics(double time_util,
                                      double space_util,
                                      double entropy_util,
                                      FrameId frame_id = FrameId(1042)) {
  return PerformanceOverlayMetrics{
      .video_codec = VideoCodec::kVp8,
      .audio_codec = AudioCodec::kOpus,
      .audio_bitrate_bps = 192000,
      .frame_id = frame_id,
      .fps = 60.0,
      .stream_timecode = std::chrono::milliseconds(83400),
      .target_bitrate_bps = 3500000,
      .estimated_bandwidth_bps = 4800000,
      .quantizer = 14,
      .rtt = std::chrono::milliseconds(18),
      .in_flight_frames = 4,
      .in_flight_duration = std::chrono::milliseconds(66),
      .max_in_flight_duration = std::chrono::milliseconds(360),
      .target_playout_delay = std::chrono::milliseconds(400),
      .dropped_frames = 0,
      .video_queueing_latency = std::chrono::microseconds(4200),
      .video_network_latency = std::chrono::microseconds(12500),
      .video_e2e_latency = std::chrono::milliseconds(412),
      .audio_e2e_latency = std::chrono::milliseconds(398),
      .late_video_frames = 0,
      .retransmit_rate_percent = 0.2,
      .encode_wall_time = std::chrono::microseconds(7500),
      .encoded_frame_bytes = 12697,
      .time_utilization = time_util,
      .space_utilization = space_util,
      .entropy_utilization = entropy_util,
  };
}

void ExpectFrameUnmodified(const TestYuvFrame& frame, uint8_t value) {
  for (uint8_t val : frame.y_plane) {
    ASSERT_EQ(val, value);
  }
  for (uint8_t val : frame.u_plane) {
    ASSERT_EQ(val, value);
  }
  for (uint8_t val : frame.v_plane) {
    ASSERT_EQ(val, value);
  }
}

struct ResolutionCase {
  int width;
  int height;
};

class PerformanceOverlayLayoutTest
    : public ::testing::TestWithParam<ResolutionCase> {};

TEST_P(PerformanceOverlayLayoutTest, ScalesWithResolutionAndFitsInFrame) {
  const ResolutionCase& c = GetParam();
  for (const bool use_bitmap : {true, false}) {
    PerformanceMetricsOverlay overlay =
        use_bitmap ? PerformanceMetricsOverlay::CreateWithBitmapFallback()
                   : PerformanceMetricsOverlay();
    const PerformanceOverlayLayout layout =
        overlay.ComputeLayout(c.width, c.height);

    EXPECT_GT(layout.font_pixel_size, 0);
    EXPECT_GT(layout.cell_width, 0);
    EXPECT_GT(layout.line_height, 0);
    EXPECT_EQ(layout.margin % 2, 0);
    EXPECT_EQ(layout.box_width % 2, 0);
    EXPECT_EQ(layout.box_height % 2, 0);
    EXPECT_LE(layout.margin + layout.box_width, c.width);
    EXPECT_LE(layout.margin + layout.box_height, c.height);
    EXPECT_EQ(layout.bar_width + 2 * layout.padding, layout.box_width);
    // The sync meter follows the three utilization bars, and its center tick
    // (which extends below it) stays inside the box.
    EXPECT_EQ(layout.sync_meter_y, layout.first_bar_y + 3 * layout.bar_pitch);
    EXPECT_GT(layout.sync_tick_overhang, 0);
    EXPECT_LT(
        layout.sync_meter_y + layout.bar_height + layout.sync_tick_overhang,
        layout.margin + layout.box_height);
  }
}

INSTANTIATE_TEST_SUITE_P(AllResolutions,
                         PerformanceOverlayLayoutTest,
                         ::testing::Values(ResolutionCase{320, 240},
                                           ResolutionCase{640, 480},
                                           ResolutionCase{854, 480},
                                           ResolutionCase{1280, 720},
                                           ResolutionCase{1920, 1080},
                                           ResolutionCase{3840, 2160},
                                           // Portrait: limited by width.
                                           ResolutionCase{1080, 1920}));

TEST(PerformanceMetricsOverlayTest, InvalidPlanesAreIgnored) {
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  TestYuvFrame frame(1280, 720);
  const auto expect_unmodified = [&overlay, &frame](YuvPlanes planes) {
    overlay.Draw(MakeMetrics(0.5, 0.5, 0.5), planes);
    ExpectFrameUnmodified(frame, 0);
  };

  // A luma stride narrower than a row.
  YuvPlanes planes = frame.planes();
  planes.y.stride = planes.width - 2;
  expect_unmodified(planes);

  // A chroma stride narrower than a chroma row.
  planes = frame.planes();
  planes.v.stride = planes.width / 2 - 1;
  expect_unmodified(planes);

  // Half-missing chroma (empty U with non-empty V).
  planes = frame.planes();
  planes.u.data = {};
  expect_unmodified(planes);

  // A plane too small for the image dimensions.
  planes = frame.planes();
  planes.y.data = planes.y.data.first(planes.y.data.size() - 1);
  expect_unmodified(planes);
}

TEST(PerformanceMetricsOverlayTest, LumaOnlyFrameDrawsWithoutChromaPlanes) {
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  TestYuvFrame frame(1280, 720);
  YuvPlanes planes = frame.planes();
  planes.u = {};
  planes.v = {};

  const PerformanceOverlayLayout layout = overlay.ComputeLayout(1280, 720);
  overlay.Draw(MakeMetrics(0.5, 0.5, 0.5), planes);

  EXPECT_EQ(frame.luma(layout.margin, layout.margin), kBorderLuma);
  for (uint8_t val : frame.u_plane) {
    ASSERT_EQ(val, 0);
  }
  for (uint8_t val : frame.v_plane) {
    ASSERT_EQ(val, 0);
  }
}

TEST(PerformanceMetricsOverlayTest, FrameTooSmallForOverlayIsUnmodified) {
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  TestYuvFrame frame(160, 60);
  YuvPlanes planes = frame.planes();

  overlay.Draw(MakeMetrics(0.5, 0.5, 0.5), planes);

  ExpectFrameUnmodified(frame, 0);
}

class PerformanceMetricsOverlayRenderTest
    : public ::testing::TestWithParam<ResolutionCase> {};

TEST_P(PerformanceMetricsOverlayRenderTest, RendersBoxAndBars) {
  const ResolutionCase& c = GetParam();
  PerformanceMetricsOverlay overlay;
  TestYuvFrame frame(c.width, c.height);
  YuvPlanes planes = frame.planes();
  const PerformanceOverlayLayout layout =
      overlay.ComputeLayout(c.width, c.height);

  overlay.Draw(MakeMetrics(0.5, 0.75, 0.25), planes);

  const int box_right = layout.margin + layout.box_width;
  const int box_bottom = layout.margin + layout.box_height;

  // Nothing outside the box is touched.
  EXPECT_EQ(frame.luma(layout.margin - 1, layout.margin - 1), 0);
  EXPECT_EQ(frame.luma(box_right, layout.margin), 0);
  EXPECT_EQ(frame.luma(layout.margin, box_bottom), 0);

  // Border and background (sampled in the left padding, clear of any text).
  EXPECT_EQ(frame.luma(layout.margin, layout.margin), kBorderLuma);
  EXPECT_EQ(frame.luma(box_right - 1, box_bottom - 1), kBorderLuma);
  const int bg_x = layout.margin + layout.padding / 2;
  const int bg_y = layout.margin + layout.box_height / 2;
  EXPECT_EQ(frame.luma(bg_x, bg_y), BlendExpected(0, kBackgroundLuma));
  EXPECT_EQ(frame.u(bg_x, bg_y), BlendExpected(0, kNeutralChroma));
  EXPECT_EQ(frame.v(bg_x, bg_y), BlendExpected(0, kNeutralChroma));

  // Each bar is filled up to its utilization and shows the track beyond it.
  const int bar_x = layout.margin + layout.padding;
  const double utilizations[] = {0.5, 0.75, 0.25};
  for (int i = 0; i < 3; ++i) {
    const int bar_y = layout.first_bar_y + i * layout.bar_pitch;
    const int filled_x =
        bar_x + static_cast<int>((utilizations[i] - 0.1) * layout.bar_width);
    const int empty_x =
        bar_x + static_cast<int>((utilizations[i] + 0.1) * layout.bar_width);
    for (int dy = 0; dy < layout.bar_height; ++dy) {
      EXPECT_EQ(frame.luma(filled_x, bar_y + dy), kNormalBarLuma)
          << "bar " << i;
      EXPECT_EQ(frame.luma(empty_x, bar_y + dy), kTrackLuma) << "bar " << i;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(AllResolutions,
                         PerformanceMetricsOverlayRenderTest,
                         ::testing::Values(ResolutionCase{640, 480},
                                           ResolutionCase{1280, 720},
                                           ResolutionCase{1920, 1080},
                                           ResolutionCase{3840, 2160}));

TEST(PerformanceMetricsOverlayTest, OverloadUtilizationHighlighted) {
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  TestYuvFrame frame(1280, 720);
  YuvPlanes planes = frame.planes();
  const PerformanceOverlayLayout layout =
      overlay.ComputeLayout(frame.width, frame.height);

  overlay.Draw(MakeMetrics(1.5, 0.2, 0.3), planes);

  // The over-budget bar is capped at full width and highlighted.
  const int bar_end_x = layout.margin + layout.padding + layout.bar_width - 1;
  EXPECT_EQ(frame.luma(bar_end_x, layout.first_bar_y), kOverloadBarLuma);
}

TEST(PerformanceMetricsOverlayTest, NonFiniteUtilizationTreatedAsZero) {
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  TestYuvFrame frame(1280, 720);
  YuvPlanes planes = frame.planes();
  const PerformanceOverlayLayout layout =
      overlay.ComputeLayout(frame.width, frame.height);

  PerformanceOverlayMetrics metrics{};
  metrics.fps = std::numeric_limits<double>::quiet_NaN();
  metrics.retransmit_rate_percent = std::numeric_limits<double>::quiet_NaN();
  metrics.time_utilization = std::numeric_limits<double>::quiet_NaN();
  metrics.space_utilization = std::numeric_limits<double>::infinity();
  metrics.entropy_utilization = -std::numeric_limits<double>::infinity();

  overlay.Draw(metrics, planes);

  const int bar_x = layout.margin + layout.padding;
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(frame.luma(bar_x, layout.first_bar_y + i * layout.bar_pitch),
              kTrackLuma)
        << "bar " << i;
  }
}

TEST(PerformanceMetricsOverlayTest, RespectsPlaneOffsetsAndStrides) {
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  TestYuvFrame frame(1300, 740);
  constexpr int kOffset = 10;
  YuvPlanes planes = frame.planes(kOffset, kOffset, 1280, 720);
  const PerformanceOverlayLayout layout =
      overlay.ComputeLayout(planes.width, planes.height);

  overlay.Draw(MakeMetrics(0.5, 0.5, 0.5), planes);

  const int box_right = kOffset + layout.margin + layout.box_width;
  const int box_bottom = kOffset + layout.margin + layout.box_height;
  EXPECT_EQ(frame.luma(kOffset + layout.margin, kOffset + layout.margin),
            kBorderLuma);
  EXPECT_EQ(frame.luma(box_right - 1, box_bottom - 1), kBorderLuma);
  EXPECT_EQ(frame.luma(box_right, box_bottom - 1), 0);
  EXPECT_EQ(frame.luma(layout.margin, layout.margin), 0);
  const int bg_x = kOffset + layout.margin + layout.padding / 2;
  const int bg_y = kOffset + layout.margin + layout.box_height / 2;
  EXPECT_EQ(frame.u(bg_x, bg_y), BlendExpected(0, kNeutralChroma));
  EXPECT_EQ(frame.v(bg_x, bg_y), BlendExpected(0, kNeutralChroma));
}

TEST(PerformanceMetricsOverlayTest,
     SemiTransparentBackgroundPreservesUnderlyingVideo) {
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  constexpr uint8_t kInitialVal = 200;
  TestYuvFrame frame(1280, 720, kInitialVal);
  YuvPlanes planes = frame.planes();
  const PerformanceOverlayLayout layout =
      overlay.ComputeLayout(frame.width, frame.height);

  overlay.Draw(MakeMetrics(0.5, 0.5, 0.5), planes);

  const int bg_x = layout.margin + layout.padding / 2;
  const int bg_y = layout.margin + layout.box_height / 2;
  EXPECT_EQ(frame.luma(bg_x, bg_y),
            BlendExpected(kInitialVal, kBackgroundLuma));
  EXPECT_EQ(frame.u(bg_x, bg_y), BlendExpected(kInitialVal, kNeutralChroma));
  EXPECT_EQ(frame.v(bg_x, bg_y), BlendExpected(kInitialVal, kNeutralChroma));
  EXPECT_EQ(frame.luma(layout.margin - 1, layout.margin - 1), kInitialVal);
}

// Luma samples of the A/V sync meter a short distance to either side of its
// center, clear of the center tick, plus the part of the tick below the meter.
struct SyncMeterSamples {
  uint8_t left;
  uint8_t right;
  uint8_t center_tick;
};

SyncMeterSamples SampleSyncMeter(const TestYuvFrame& frame,
                                 const PerformanceOverlayLayout& layout) {
  const int center_x = layout.margin + layout.padding + layout.bar_width / 2;
  const int distance = std::max(4, layout.font_pixel_size / 3);
  const int y = layout.sync_meter_y + layout.bar_height / 2;
  return SyncMeterSamples{
      .left = frame.luma(center_x - distance, y),
      .right = frame.luma(center_x + distance, y),
      .center_tick =
          frame.luma(center_x, layout.sync_meter_y + layout.bar_height),
  };
}

TEST(PerformanceMetricsOverlayTest, SyncMeterEmptyWhenLatencyUnknown) {
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  TestYuvFrame frame(1280, 720);
  YuvPlanes planes = frame.planes();
  const PerformanceOverlayLayout layout =
      overlay.ComputeLayout(frame.width, frame.height);
  PerformanceOverlayMetrics metrics = MakeMetrics(0.5, 0.5, 0.5);
  metrics.audio_e2e_latency.reset();

  overlay.Draw(metrics, planes);

  const SyncMeterSamples samples = SampleSyncMeter(frame, layout);
  EXPECT_EQ(samples.left, kTrackLuma);
  EXPECT_EQ(samples.right, kTrackLuma);
  EXPECT_EQ(samples.center_tick, kSyncCenterTickLuma);
}

struct SyncCase {
  int video_latency_ms;
  int audio_latency_ms;
  uint8_t expected_left_luma;
  uint8_t expected_right_luma;
};

class PerformanceMetricsOverlaySyncTest
    : public ::testing::TestWithParam<SyncCase> {};

TEST_P(PerformanceMetricsOverlaySyncTest, FillsTowardSkewAndHighlightsIt) {
  const SyncCase& c = GetParam();
  PerformanceMetricsOverlay overlay =
      PerformanceMetricsOverlay::CreateWithBitmapFallback();
  TestYuvFrame frame(1280, 720);
  YuvPlanes planes = frame.planes();
  const PerformanceOverlayLayout layout =
      overlay.ComputeLayout(frame.width, frame.height);
  PerformanceOverlayMetrics metrics = MakeMetrics(0.5, 0.5, 0.5);
  metrics.video_e2e_latency = std::chrono::milliseconds(c.video_latency_ms);
  metrics.audio_e2e_latency = std::chrono::milliseconds(c.audio_latency_ms);

  overlay.Draw(metrics, planes);

  const SyncMeterSamples samples = SampleSyncMeter(frame, layout);
  EXPECT_EQ(samples.left, c.expected_left_luma);
  EXPECT_EQ(samples.right, c.expected_right_luma);
  EXPECT_EQ(samples.center_tick, kSyncCenterTickLuma);
}

INSTANTIATE_TEST_SUITE_P(
    AllSkews,
    PerformanceMetricsOverlaySyncTest,
    ::testing::Values(
        // In sync.
        SyncCase{400, 400, kTrackLuma, kTrackLuma},
        // Audio leads (video is played out later): fills left of center.
        SyncCase{412, 398, kNormalBarLuma, kTrackLuma},
        SyncCase{400 + kMaxUndetectableAudioLead.count() + 55, 400,
                 kOverloadBarLuma, kTrackLuma},
        // Audio lags (audio is played out later): fills right of center.
        SyncCase{400, 430, kTrackLuma, kNormalBarLuma},
        SyncCase{400, 400 + kMaxUndetectableAudioLag.count() + 75, kTrackLuma,
                 kOverloadBarLuma},
        // Skew beyond the meter's range is clamped.
        SyncCase{400, 400 + 10 * kSyncMeterRange.count(), kTrackLuma,
                 kOverloadBarLuma}));

TEST(PerformanceMetricsOverlayTest, ExtremeValuesStayInsideBox) {
  for (const bool use_bitmap : {true, false}) {
    PerformanceMetricsOverlay overlay =
        use_bitmap ? PerformanceMetricsOverlay::CreateWithBitmapFallback()
                   : PerformanceMetricsOverlay();
    TestYuvFrame frame(1920, 1080);
    YuvPlanes planes = frame.planes();
    const PerformanceOverlayLayout layout =
        overlay.ComputeLayout(frame.width, frame.height);

    const PerformanceOverlayMetrics metrics{
        .video_codec = VideoCodec::kHevc,
        .audio_codec = AudioCodec::kNotSpecified,
        .audio_bitrate_bps = 512000,
        .is_remoting = true,
        .source_width = 7680,
        .source_height = 4320,
        .frame_id = FrameId(9999999999),
        .fps = 240.0,
        .stream_timecode = std::chrono::hours(1234),
        .target_bitrate_bps = 2'000'000'000,
        .estimated_bandwidth_bps = 2'000'000'000,
        .quantizer = 63,
        .rtt = std::chrono::hours(99),
        .in_flight_frames = 123456789,
        .in_flight_duration = std::chrono::hours(99),
        .max_in_flight_duration = std::chrono::hours(88),
        .target_playout_delay = std::chrono::hours(99),
        .dropped_frames = 987654321,
        .video_queueing_latency = std::chrono::hours(99),
        .video_network_latency = std::chrono::hours(99),
        .video_e2e_latency = std::chrono::hours(99),
        .audio_e2e_latency = std::chrono::milliseconds(0),
        .late_video_frames = 987654321,
        .retransmit_rate_percent = 100.0,
        .encode_wall_time = std::chrono::seconds(99),
        .encoded_frame_bytes = 99'999'999,
        .time_utilization = 99.0,
        .space_utilization = 99.0,
        .entropy_utilization = 99.0,
    };

    overlay.Draw(metrics, planes);

    const int box_left = layout.margin;
    const int box_top = layout.margin;
    const int box_right = box_left + layout.box_width;
    const int box_bottom = box_top + layout.box_height;

    // No pixel outside the box is modified, in either luma or chroma.
    for (int y = 0; y < frame.height; ++y) {
      for (int x = 0; x < frame.width; ++x) {
        if (x >= box_left && x < box_right && y >= box_top && y < box_bottom) {
          continue;
        }
        ASSERT_EQ(frame.luma(x, y), 0) << "(" << x << ", " << y << ")";
        ASSERT_EQ(frame.u(x, y), 0) << "(" << x << ", " << y << ")";
        ASSERT_EQ(frame.v(x, y), 0) << "(" << x << ", " << y << ")";
      }
    }

    // Long text is clipped before reaching the right padding or border.
    for (int y = box_top + 1; y < box_bottom - 1; ++y) {
      for (int x = box_right - layout.padding; x < box_right - 1; ++x) {
        ASSERT_EQ(frame.luma(x, y), BlendExpected(0, kBackgroundLuma))
            << "(" << x << ", " << y << ")";
      }
      ASSERT_EQ(frame.luma(box_right - 1, y), kBorderLuma) << "y=" << y;
    }
  }
}

TEST(PerformanceMetricsSmootherTest,
     HoldsDisplayBetweenRefreshesAndAveragesWindow) {
  PerformanceMetricsSmoother smoother(PerformanceMetricsSmoother::Config{
      .smoothing_window = std::chrono::seconds(1),
      .refresh_interval = std::chrono::milliseconds(500),
  });
  const Clock::time_point t0 = Clock::time_point(std::chrono::seconds(10));

  PerformanceOverlayMetrics m0 = MakeMetrics(0.20, 0.40, 0.10, FrameId(1));
  m0.fps = 60.0;
  m0.quantizer = 10;
  m0.rtt = std::chrono::milliseconds(10);
  m0.in_flight_frames = 1;
  m0.in_flight_duration = std::chrono::milliseconds(10);
  m0.encode_wall_time = std::chrono::milliseconds(4);
  m0.encoded_frame_bytes = 4000;

  // First call displays immediately.
  const PerformanceOverlayMetrics first = smoother.Update(t0, m0);
  EXPECT_EQ(first.frame_id, FrameId(1));
  EXPECT_EQ(first.quantizer, 10);
  EXPECT_DOUBLE_EQ(first.time_utilization, 0.20);

  // Sample before refresh_interval is accumulated but does not change display.
  PerformanceOverlayMetrics m1 = MakeMetrics(0.80, 1.00, 0.50, FrameId(15));
  m1.fps = 30.0;
  m1.quantizer = 40;
  m1.rtt = std::chrono::milliseconds(40);
  m1.in_flight_frames = 4;
  m1.in_flight_duration = std::chrono::milliseconds(40);
  m1.encode_wall_time = std::chrono::milliseconds(10);
  m1.encoded_frame_bytes = 10000;
  const PerformanceOverlayMetrics held =
      smoother.Update(t0 + std::chrono::milliseconds(250), m1);
  EXPECT_EQ(held.frame_id, FrameId(1));
  EXPECT_EQ(held.quantizer, 10);
  EXPECT_DOUBLE_EQ(held.time_utilization, 0.20);

  // At refresh_interval, all three samples in the 1s window are averaged.
  PerformanceOverlayMetrics m2 = MakeMetrics(0.50, 0.70, 0.30, FrameId(30));
  m2.fps = 60.0;
  m2.quantizer = 10;
  m2.rtt = std::chrono::milliseconds(10);
  m2.in_flight_frames = 1;
  m2.in_flight_duration = std::chrono::milliseconds(10);
  m2.encode_wall_time = std::chrono::milliseconds(7);
  m2.encoded_frame_bytes = 7000;
  const PerformanceOverlayMetrics refreshed =
      smoother.Update(t0 + std::chrono::milliseconds(500), m2);
  EXPECT_EQ(refreshed.frame_id, FrameId(30));
  EXPECT_NEAR(refreshed.fps, 50.0, 1e-6);
  EXPECT_EQ(refreshed.quantizer, 20);
  EXPECT_EQ(refreshed.rtt, std::chrono::milliseconds(20));
  EXPECT_EQ(refreshed.in_flight_frames, 2u);
  EXPECT_EQ(refreshed.in_flight_duration, std::chrono::milliseconds(20));
  EXPECT_EQ(refreshed.encode_wall_time, std::chrono::milliseconds(7));
  EXPECT_EQ(refreshed.encoded_frame_bytes, 7000);
  EXPECT_NEAR(refreshed.time_utilization, 0.50, 1e-6);
  EXPECT_NEAR(refreshed.space_utilization, 0.70, 1e-6);
  EXPECT_NEAR(refreshed.entropy_utilization, 0.30, 1e-6);
}

TEST(PerformanceMetricsSmootherTest, EvictsSamplesOlderThanSmoothingWindow) {
  PerformanceMetricsSmoother smoother(PerformanceMetricsSmoother::Config{
      .smoothing_window = std::chrono::seconds(1),
      .refresh_interval = std::chrono::milliseconds(500),
  });
  const Clock::time_point t0 = Clock::time_point(std::chrono::seconds(10));

  PerformanceOverlayMetrics spike = MakeMetrics(2.0, 2.0, 2.0, FrameId(1));
  spike.quantizer = 63;
  smoother.Update(t0, spike);

  PerformanceOverlayMetrics steady = MakeMetrics(0.25, 0.50, 0.25, FrameId(61));
  steady.quantizer = 12;
  const PerformanceOverlayMetrics after_window =
      smoother.Update(t0 + std::chrono::milliseconds(1100), steady);
  EXPECT_EQ(after_window.quantizer, 12);
  EXPECT_NEAR(after_window.time_utilization, 0.25, 1e-6);
  EXPECT_NEAR(after_window.space_utilization, 0.50, 1e-6);
  EXPECT_NEAR(after_window.entropy_utilization, 0.25, 1e-6);
}

TEST(PerformanceMetricsSmootherTest,
     RefreshesImmediatelyOnStructuralStreamChange) {
  PerformanceMetricsSmoother smoother(PerformanceMetricsSmoother::Config{
      .smoothing_window = std::chrono::seconds(1),
      .refresh_interval = std::chrono::milliseconds(500),
  });
  const Clock::time_point t0 = Clock::time_point(std::chrono::seconds(10));

  PerformanceOverlayMetrics vp8 = MakeMetrics(0.3, 0.4, 0.2, FrameId(1));
  vp8.video_codec = VideoCodec::kVp8;
  smoother.Update(t0, vp8);

  PerformanceOverlayMetrics vp9 = MakeMetrics(0.5, 0.6, 0.4, FrameId(2));
  vp9.video_codec = VideoCodec::kVp9;
  const PerformanceOverlayMetrics updated =
      smoother.Update(t0 + std::chrono::milliseconds(16), vp9);
  EXPECT_EQ(updated.video_codec, VideoCodec::kVp9);
  EXPECT_EQ(updated.frame_id, FrameId(2));
}

TEST(PerformanceMetricsSmootherTest,
     SanitizesNonFiniteValuesAndHandlesBackwardsClock) {
  PerformanceMetricsSmoother smoother(PerformanceMetricsSmoother::Config{
      .smoothing_window = std::chrono::seconds(1),
      .refresh_interval = std::chrono::milliseconds(500),
  });
  const Clock::time_point t0 = Clock::time_point(std::chrono::seconds(10));

  PerformanceOverlayMetrics bad =
      MakeMetrics(std::numeric_limits<double>::quiet_NaN(),
                  std::numeric_limits<double>::infinity(),
                  -std::numeric_limits<double>::infinity(), FrameId(1));
  bad.fps = std::numeric_limits<double>::quiet_NaN();
  const PerformanceOverlayMetrics first = smoother.Update(t0, bad);
  EXPECT_DOUBLE_EQ(first.fps, 0.0);
  EXPECT_DOUBLE_EQ(first.time_utilization, 0.0);
  EXPECT_DOUBLE_EQ(first.space_utilization, 0.0);
  EXPECT_DOUBLE_EQ(first.entropy_utilization, 0.0);

  // A backwards clock jump clears stale samples and refreshes immediately.
  PerformanceOverlayMetrics good = MakeMetrics(0.4, 0.6, 0.2, FrameId(2));
  good.fps = 60.0;
  const PerformanceOverlayMetrics reset =
      smoother.Update(t0 - std::chrono::seconds(1), good);
  EXPECT_DOUBLE_EQ(reset.fps, 60.0);
  EXPECT_DOUBLE_EQ(reset.time_utilization, 0.4);
  EXPECT_DOUBLE_EQ(reset.space_utilization, 0.6);
  EXPECT_DOUBLE_EQ(reset.entropy_utilization, 0.2);
}

}  // namespace
}  // namespace openscreen::cast
