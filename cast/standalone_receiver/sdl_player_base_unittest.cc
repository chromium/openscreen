// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/standalone_receiver/sdl_player_base.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cast/streaming/public/encoded_frame.h"
#include "cast/streaming/public/receiver.h"
#include "cast/streaming/public/session_config.h"
#include "gtest/gtest.h"
#include "platform/api/time.h"
#include "platform/test/fake_clock.h"
#include "platform/test/fake_task_runner.h"

namespace openscreen::cast {
namespace {

using std::chrono::milliseconds;

// Minimal valid RFC 6716 Opus frame (10 ms stereo CELT-only fullband silence).
constexpr std::array<uint8_t, 3> kOpusSilenceFrame = {0xF4, 0xFF, 0xFE};
constexpr int kAudioSampleRate = 48000;
constexpr int kSamplesPer10Ms = kAudioSampleRate / 100;

// Non-pumping offset added to FakeClock::now() to simulate CPU time spent in
// ConsumeNextFrame()/Decode() and RenderNextFrame() without calling
// FakeClock::Advance() re-entrantly from inside FakeTaskRunner.
Clock::duration g_simulated_cpu_offset{};

Clock::time_point NowWithSimulatedCpuTime() {
  return FakeClock::now() + g_simulated_cpu_offset;
}

class ScopedCpuOffsetReset {
 public:
  ScopedCpuOffsetReset() { g_simulated_cpu_offset = Clock::duration::zero(); }
  ~ScopedCpuOffsetReset() { g_simulated_cpu_offset = Clock::duration::zero(); }
};

struct PlayoutReport {
  FrameId frame_id;
  RtpTimeTicks rtp_timestamp;
  Clock::time_point playout_time;
};

class FakeReceiver final : public Receiver {
 public:
  explicit FakeReceiver(Clock::duration consume_cost = Clock::duration::zero(),
                        milliseconds target_playout_delay = milliseconds(400))
      : config_(/*sender_ssrc=*/1001,
                /*receiver_ssrc=*/2002,
                kAudioSampleRate,
                /*channels=*/2,
                target_playout_delay,
                /*aes_secret_key=*/{},
                /*aes_iv_mask=*/{},
                /*is_pli_enabled=*/false,
                StreamType::kAudio,
                /*are_receiver_event_logs_enabled=*/true),
        consume_cost_(consume_cost) {}

  const SessionConfig& config() const override { return config_; }

  void SetConsumer(Consumer* consumer) override { consumer_ = consumer; }

  void SetPlayerProcessingTime(Clock::duration needed_time) override {
    player_processing_time_ = std::max(Clock::duration::zero(), needed_time);
    processing_time_updates_.push_back(player_processing_time_);
  }

  Error ReportPlayoutEvent(FrameId frame_id,
                           RtpTimeTicks rtp_timestamp,
                           Clock::time_point playout_time) override {
    playout_reports_.push_back(
        PlayoutReport{frame_id, rtp_timestamp, playout_time});
    return Error::None();
  }

  void RequestKeyFrame() override {}

  std::optional<size_t> AdvanceToNextFrame() override {
    if (queued_frames_.empty()) {
      return std::nullopt;
    }
    return queued_frames_.front().payload.size();
  }

  EncodedFrame ConsumeNextFrame(ByteBuffer buffer) override {
    g_simulated_cpu_offset += consume_cost_;
    QueuedFrame next = std::move(queued_frames_.front());
    queued_frames_.pop_front();
    std::memcpy(buffer.data(), next.payload.data(), next.payload.size());
    // Mirror ReceiverImpl::ConsumeNextFrame(), which subtracts
    // `player_processing_time_` from the target playout time.
    const Clock::time_point reference_time =
        next.target_playout_time - player_processing_time_;
    return EncodedFrame(EncodedFrame::Dependency::kKeyFrame, next.frame_id,
                        next.frame_id, next.rtp_timestamp, reference_time,
                        milliseconds::zero(),
                        ByteView(buffer.data(), next.payload.size()));
  }

  void EnqueueFrame(FrameId frame_id,
                    RtpTimeTicks rtp_timestamp,
                    Clock::time_point target_playout_time) {
    queued_frames_.push_back(QueuedFrame{
        .frame_id = frame_id,
        .rtp_timestamp = rtp_timestamp,
        .target_playout_time = target_playout_time,
        .payload = std::vector<uint8_t>(kOpusSilenceFrame.begin(),
                                        kOpusSilenceFrame.end()),
    });
  }

  void NotifyFramesReady() {
    while (consumer_ && !queued_frames_.empty()) {
      const size_t before = queued_frames_.size();
      consumer_->OnFramesReady(queued_frames_.front().payload.size());
      if (queued_frames_.size() == before) {
        break;  // Consumer pipeline is full.
      }
    }
  }

  const std::vector<Clock::duration>& processing_time_updates() const {
    return processing_time_updates_;
  }
  const std::vector<PlayoutReport>& playout_reports() const {
    return playout_reports_;
  }

 private:
  struct QueuedFrame {
    FrameId frame_id;
    RtpTimeTicks rtp_timestamp;
    Clock::time_point target_playout_time;
    std::vector<uint8_t> payload;
  };

  SessionConfig config_;
  const Clock::duration consume_cost_;
  Consumer* consumer_ = nullptr;
  Clock::duration player_processing_time_ = kDefaultPlayerProcessingTime;
  std::deque<QueuedFrame> queued_frames_;
  std::vector<Clock::duration> processing_time_updates_;
  std::vector<PlayoutReport> playout_reports_;
};

class TestSDLPlayer final : public SDLPlayerBase {
 public:
  TestSDLPlayer(TaskRunner& task_runner,
                Receiver& receiver,
                Clock::duration render_cost,
                Clock::duration lead_time,
                std::string codec_name = "opus",
                std::function<void()> on_fatal_error = {})
      : SDLPlayerBase(
            &NowWithSimulatedCpuTime,
            task_runner,
            receiver,
            std::move(codec_name),
            [this, on_fatal_error = std::move(on_fatal_error)] {
              fatal_error_called_ = true;
              if (on_fatal_error) {
                on_fatal_error();
              }
            },
            "audio"),
        render_cost_(render_cost),
        lead_time_(lead_time) {}

  const std::vector<Clock::time_point>& present_times() const {
    return present_times_;
  }
  const std::vector<Clock::time_point>& scheduled_presentation_times() const {
    return scheduled_presentation_times_;
  }
  bool fatal_error_called() const { return fatal_error_called_; }

 private:
  ErrorOr<Clock::time_point> RenderNextFrame(
      const PresentableFrame& frame) override {
    g_simulated_cpu_offset += render_cost_;
    scheduled_presentation_times_.push_back(frame.presentation_time);
    return frame.presentation_time - lead_time_;
  }

  bool RenderWhileIdle(const PresentableFrame* frame) override { return false; }

  void Present() override {
    present_times_.push_back(NowWithSimulatedCpuTime());
  }

  const Clock::duration render_cost_;
  const Clock::duration lead_time_;
  std::vector<Clock::time_point> scheduled_presentation_times_;
  std::vector<Clock::time_point> present_times_;
  bool fatal_error_called_ = false;
};

TEST(SDLPlayerBaseTest, ProcessingTimeExcludesPipelineQueueWait) {
  ScopedCpuOffsetReset cpu_offset_reset;
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  // Simulate 3 ms consume/decode + 2 ms render (5 ms active per frame).
  FakeReceiver receiver(/*consume_cost=*/milliseconds(3));
  TestSDLPlayer player(task_runner, receiver,
                       /*render_cost=*/milliseconds(2),
                       /*lead_time=*/Clock::duration::zero());

  const Clock::time_point base_playout =
      NowWithSimulatedCpuTime() + milliseconds(400);
  // Queue 16 frames (exceeding kMaxFramesInPipeline = 8) all arriving ~400 ms
  // before playout, matching real Cast streaming buffer fill.
  constexpr int kNumFrames = 16;
  for (int i = 0; i < kNumFrames; ++i) {
    receiver.EnqueueFrame(
        FrameId::first() + i,
        RtpTimeTicks() + RtpTimeDelta::FromTicks(i * kSamplesPer10Ms),
        base_playout + milliseconds(i * 10));
  }
  receiver.NotifyFramesReady();

  // Advance through all scheduled presentations.
  clock.Advance(milliseconds(600));
  ASSERT_FALSE(player.fatal_error_called());
  ASSERT_EQ(receiver.playout_reports().size(), static_cast<size_t>(kNumFrames));

  // Every SetPlayerProcessingTime update must reflect only active consume +
  // decode + render time (~5 ms), never the ~350 ms wait in frames_to_render_.
  // Exceeding render_cost (2 ms) also confirms non-zero decode_time is counted.
  ASSERT_FALSE(receiver.processing_time_updates().empty());
  for (Clock::duration reported : receiver.processing_time_updates()) {
    EXPECT_LE(reported, milliseconds(6));
  }
  EXPECT_GT(receiver.processing_time_updates().back(), milliseconds(3));

  // Because processing time never spikes past kMaxPlayoutDrift (100 ms),
  // presentation times stay strictly spaced by 10 ms with no resync jump.
  ASSERT_EQ(player.scheduled_presentation_times().size(),
            static_cast<size_t>(kNumFrames));
  for (int i = 1; i < kNumFrames; ++i) {
    EXPECT_EQ(player.scheduled_presentation_times()[i] -
                  player.scheduled_presentation_times()[i - 1],
              milliseconds(10));
  }
}

TEST(SDLPlayerBaseTest, ReportPlayoutEventIncludesSubclassLeadTime) {
  ScopedCpuOffsetReset cpu_offset_reset;
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  FakeReceiver receiver;
  constexpr auto kAudioLeadTime = milliseconds(21);
  TestSDLPlayer player(task_runner, receiver,
                       /*render_cost=*/milliseconds(1), kAudioLeadTime);

  // Frame 0 uses kDefaultPlayerProcessingTime (50 ms), so its target
  // presentation time is `target_playout - 50 ms`.
  const Clock::time_point target_playout =
      NowWithSimulatedCpuTime() + milliseconds(400);
  const Clock::time_point expected_presentation =
      target_playout - Receiver::kDefaultPlayerProcessingTime;
  receiver.EnqueueFrame(FrameId::first(), RtpTimeTicks(), target_playout);
  receiver.NotifyFramesReady();

  clock.Advance(milliseconds(450));
  ASSERT_FALSE(player.fatal_error_called());
  ASSERT_EQ(player.present_times().size(), 1u);
  ASSERT_EQ(receiver.playout_reports().size(), 1u);

  // Present() fires `kAudioLeadTime` early (for audio driver buffering), while
  // ReportPlayoutEvent() reports actual playout time with lead time added back.
  EXPECT_EQ(player.present_times()[0], expected_presentation - kAudioLeadTime);
  EXPECT_EQ(receiver.playout_reports()[0].playout_time, expected_presentation);
}

TEST(SDLPlayerBaseTest, FatalDecodeErrorDestroyingPlayerDoesNotCrash) {
  ScopedCpuOffsetReset cpu_offset_reset;
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  FakeReceiver receiver;
  bool destroyed = false;
  std::unique_ptr<TestSDLPlayer> player;
  player = std::make_unique<TestSDLPlayer>(
      task_runner, receiver, /*render_cost=*/Clock::duration::zero(),
      /*lead_time=*/Clock::duration::zero(), "nonexistent_codec_for_test", [&] {
        destroyed = true;
        player.reset();
      });

  receiver.EnqueueFrame(FrameId::first(), RtpTimeTicks(),
                        NowWithSimulatedCpuTime() + milliseconds(400));
  receiver.NotifyFramesReady();
  EXPECT_TRUE(destroyed);
  EXPECT_EQ(player, nullptr);
}

}  // namespace
}  // namespace openscreen::cast
