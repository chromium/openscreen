// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/streaming/sender_packet_router.h"

#include <chrono>
#include <span>
#include <utility>
#include <vector>

#include "cast/streaming/impl/rtp_defines.h"
#include "cast/streaming/impl/statistics_collector.h"
#include "cast/streaming/public/constants.h"
#include "cast/streaming/testing/mock_environment.h"
#include "cast/streaming/testing/simple_socket_subscriber.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/base/ip_address.h"
#include "platform/test/fake_clock.h"
#include "platform/test/fake_task_runner.h"
#include "util/big_endian.h"
#include "util/chrono_helpers.h"
#include "util/osp_logging.h"

using testing::_;
using testing::ElementsAreArray;
using testing::Mock;
using testing::Return;

namespace openscreen::cast {
namespace {

const IPEndpoint kRemoteEndpoint{
    // Use a random IPv6 address in the range reserved for "documentation
    // purposes."
    IPAddress::Parse("2001:db8:0d93:69c2:fd1a:49a6:a7c0:e8a6").value(), 25476};

const IPEndpoint kUnexpectedEndpoint{
    IPAddress::Parse("2001:db8:0d93:69c2:fd1a:49a6:a7c0:e8a7").value(), 25476};

// Limited burst parameters to simplify unit testing.
constexpr int kMaxPacketsPerBurst = 3;
constexpr auto kBurstInterval = milliseconds(10);

constexpr Ssrc kAudioReceiverSsrc = 2;
constexpr Ssrc kVideoReceiverSsrc = 32;

const uint8_t kGarbagePacket[] = {
    0x42, 0x61, 0x16, 0x17, 0x26, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x69,
    0x6e, 0x67, 0x2f, 0x63, 0x61, 0x73, 0x74, 0x2f, 0x63, 0x6f, 0x6d, 0x70,
    0x6f, 0x75, 0x6e, 0x64, 0x5f, 0x72, 0x74, 0x63, 0x70, 0x5f};

// clang-format off
const uint8_t kValidAudioRtcpPacket[] = {
    0b10000000,  // Version=2, Padding=no, ReportCount=0.
    201,  // RTCP Packet type byte.
    0x00, 0x01,  // Length of remainder of packet, in 32-bit words.
    0x00, 0x00, 0x00, 0x02,  // Receiver SSRC.
};

const uint8_t kValidAudioRtpPacket[] = {
    0b10000000,  // Version/Padding byte.
    96,  // Payload type byte.
    0xbe, 0xef,  // Sequence number.
    9, 8, 7, 6,  // RTP timestamp.
    0, 0, 0, 2,  // SSRC.
    0b10000000,  // Is key frame, no extensions.
    5,  // Frame ID.
    0xa, 0xb,  // Packet ID.
    0xa, 0xc,  // Max packet ID.
    0xf, 0xe, 0xd, 0xc, 0xb, 0xa, 0x9, 0x8,  // Payload.
};
// clang-format on

// Returns a copy of an `original` RTCP packet, but with its send-to SSRC
// modified to the given `alternate_ssrc`.
std::vector<uint8_t> MakeRtcpPacketWithAlternateReceiverSsrc(
    ByteView original,
    Ssrc alternate_ssrc) {
  constexpr int kOffsetToSsrcField = 4;
  std::vector<uint8_t> out(original.begin(), original.end());
  OSP_CHECK_GE(out.size(), kOffsetToSsrcField + sizeof(uint32_t));
  WriteBigEndian(uint32_t{alternate_ssrc}, out.data() + kOffsetToSsrcField);
  return out;
}

// Serializes the `flag` and `send_time` into the front of `buffer` so the tests
// can make unique packets and confirm their identities after passing through
// various components.
ByteBuffer MakeFakePacketWithFlag(char flag,
                                  Clock::time_point send_time,
                                  ByteBuffer buffer) {
  const Clock::duration::rep ticks = send_time.time_since_epoch().count();
  const auto packet_size = sizeof(ticks) + sizeof(flag);
  buffer = buffer.subspan(0, packet_size);
  OSP_CHECK_EQ(buffer.size(), packet_size);
  WriteBigEndian(ticks, buffer.data());
  buffer[sizeof(ticks)] = flag;
  return buffer;
}

// Same as MakeFakePacketWithFlag(), but for tests that don't use the flag.
ByteBuffer MakeFakePacket(Clock::time_point send_time, ByteBuffer buffer) {
  return MakeFakePacketWithFlag('?', send_time, buffer);
}

// Returns the flag that was placed in the given `fake_packet`, or '?' if
// unknown.
char ParseFlag(ByteView fake_packet) {
  constexpr auto kFlagOffset = sizeof(Clock::duration::rep);
  if (fake_packet.size() == (kFlagOffset + sizeof(char))) {
    return static_cast<char>(fake_packet[kFlagOffset]);
  }
  return '?';
}

// Deserializes and returns the timestamp that was placed in the given `packet`
// by MakeFakePacketWithFlag().
Clock::time_point ParseTimestamp(ByteView fake_packet) {
  Clock::duration::rep ticks = 0;
  if (fake_packet.size() >= sizeof(ticks)) {
    ticks = ReadBigEndian<Clock::duration::rep>(fake_packet);
  }
  return Clock::time_point() + Clock::duration(ticks);
}

// Returns an empty version of `buffer`.
ByteBuffer ToEmptyPacketBuffer(Clock::time_point send_time, ByteBuffer buffer) {
  return buffer.subspan(0, 0);
}

class MockSender : public SenderPacketRouter::Sender {
 public:
  MockSender() = default;
  ~MockSender() override = default;

  MOCK_METHOD(void,
              OnReceivedRtcpPacket,
              (Clock::time_point arrival_time, ByteView packet),
              (override));
  MOCK_METHOD(ByteBuffer,
              GetRtcpPacketForImmediateSend,
              (Clock::time_point send_time, ByteBuffer buffer),
              (override));
  MOCK_METHOD(ByteBuffer,
              GetRtpPacketForImmediateSend,
              (Clock::time_point send_time, ByteBuffer buffer),
              (override));
  MOCK_METHOD(Clock::time_point, GetRtpResumeTime, (), (override));
  MOCK_METHOD(RtpTimeTicks, GetLastRtpTimestamp, (), (const, override));
  MOCK_METHOD(bool, WasLastRtpPacketRetransmission, (), (const, override));
  MOCK_METHOD(StreamType, GetStreamType, (), (const, override));
};

class SenderPacketRouterTest : public testing::Test {
 public:
  SenderPacketRouterTest()
      : clock_(Clock::now()),
        task_runner_(clock_),
        env_(&FakeClock::now, task_runner_),
        router_(env_, kMaxPacketsPerBurst, kBurstInterval) {
    env_.SetSocketSubscriber(&socket_subscriber_);
  }

  ~SenderPacketRouterTest() override = default;

  MockEnvironment* env() { return &env_; }
  FakeTaskRunner& task_runner() { return task_runner_; }
  SenderPacketRouter* router() { return &router_; }
  MockSender* audio_sender() { return &audio_sender_; }
  MockSender* video_sender() { return &video_sender_; }

  void SimulatePacketArrivedNow(const IPEndpoint& source, ByteView packet) {
    static_cast<Environment::PacketConsumer*>(&router_)->OnReceivedPacket(
        source, env_.now(), std::vector<uint8_t>(packet.begin(), packet.end()));
  }

  void AdvanceClockAndRunTasks(Clock::duration delta) { clock_.Advance(delta); }
  void RunTasksUntilIdle() { task_runner_.RunTasksUntilIdle(); }

 private:
  FakeClock clock_;
  FakeTaskRunner task_runner_;
  testing::NiceMock<MockEnvironment> env_;
  SenderPacketRouter router_;
  testing::NiceMock<MockSender> audio_sender_;
  testing::NiceMock<MockSender> video_sender_;
  SimpleSubscriber socket_subscriber_;
};

// Tests that the SenderPacketRouter is correctly configured from the specific
// burst parameters that were passed to its constructor. This confirms internal
// calculations based on these parameters.
TEST_F(SenderPacketRouterTest, IsConfiguredFromBurstParameters) {
  EXPECT_EQ(env()->GetMaxPacketSize(), router()->max_packet_size());

  // The following lower-bound/upper-bound values were hand-calculated based on
  // the arguments that were passed to the SenderPacketRouter constructor, and
  // assuming a packet size anywhere from 256 bytes to one megabyte.
  //
  // The exact value for max_burst_bitrate() is not known here because
  // Environment::GetMaxPacketSize() depends on the platform and network medium.
  // To test for an exact value would require duplicating the math in
  // SenderPacketRouter::ComputeMaxBurstBitrate() here (and then *what* would we
  // be testing?).
  EXPECT_LE(614400, router()->max_burst_bitrate());
  EXPECT_GE(2147483647, router()->max_burst_bitrate());
}

// Tests that the network bandwidth estimate does not depend on the size of the
// packets being sent. Previously, the estimate was computed in terms of packets
// rather than bytes, so periods where only small packets were sent (e.g., audio
// and RTCP while the video content is static) produced estimates far below the
// network's capacity, even when every byte was successfully received.
TEST_F(SenderPacketRouterTest, BandwidthEstimateIsIndependentOfPacketSize) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kVideoReceiverSsrc, video_sender());

  constexpr auto kRoundTripTime = milliseconds(5);

  // Sends one packet of `packet_size` bytes per burst for two full history
  // windows, simulating perfect delivery of every byte, and then returns the
  // resulting bandwidth estimate.
  const auto send_and_estimate = [&](int packet_size) {
    bool sent_this_burst = false;
    ON_CALL(*video_sender(), GetRtpPacketForImmediateSend(_, _))
        .WillByDefault([&](Clock::time_point send_time, ByteBuffer buffer) {
          if (sent_this_burst) {
            return buffer.subspan(0, 0);
          }
          sent_this_burst = true;
          return buffer.subspan(0, packet_size);
        });
    ON_CALL(*video_sender(), GetRtpResumeTime()).WillByDefault([&] {
      return env()->now();
    });

    router()->RequestRtpSend(kVideoReceiverSsrc);
    RunTasksUntilIdle();
    const Clock::time_point end = env()->now() + 2 * router()->history_window();
    while (env()->now() < end) {
      if (sent_this_burst) {
        const Clock::time_point ack_arrival_time =
            env()->now() + kRoundTripTime;
        router()->OnPayloadReceived(packet_size, ack_arrival_time,
                                    kRoundTripTime);
        router()->OnRtcpReceived(ack_arrival_time, kRoundTripTime);
        sent_this_burst = false;
      }
      AdvanceClockAndRunTasks(kBurstInterval);
    }
    return router()->ComputeNetworkBandwidth();
  };

  const int full_packet_estimate =
      send_and_estimate(router()->max_packet_size());
  const int small_packet_estimate = send_and_estimate(160);

  // When every byte sent is received, the estimate should be close to the
  // maximum burst bitrate, regardless of packet size.
  const int max_error = router()->max_burst_bitrate() / 20;  // 5%
  EXPECT_NEAR(router()->max_burst_bitrate(), full_packet_estimate, max_error);
  EXPECT_NEAR(router()->max_burst_bitrate(), small_packet_estimate, max_error);

  // Clear the default actions, which reference variables local to the lambda.
  Mock::VerifyAndClear(video_sender());
  router()->OnSenderDestroyed(kVideoReceiverSsrc);
}

TEST_F(SenderPacketRouterTest, IgnoresPacketsFromUnexpectedSources) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kAudioReceiverSsrc, audio_sender());
  EXPECT_CALL(*audio_sender(), OnReceivedRtcpPacket(_, _)).Times(0);
  SimulatePacketArrivedNow(kUnexpectedEndpoint, kValidAudioRtcpPacket);
  router()->OnSenderDestroyed(kAudioReceiverSsrc);
}

TEST_F(SenderPacketRouterTest, IgnoresInboundPacketsContainingGarbage) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kAudioReceiverSsrc, audio_sender());
  EXPECT_CALL(*audio_sender(), OnReceivedRtcpPacket(_, _)).Times(0);
  SimulatePacketArrivedNow(kUnexpectedEndpoint, kGarbagePacket);
  SimulatePacketArrivedNow(kRemoteEndpoint, kGarbagePacket);
  router()->OnSenderDestroyed(kAudioReceiverSsrc);
}

// Note: RTP packets should be ignored since it wouldn't make sense for a
// Receiver to stream media to a Sender.
TEST_F(SenderPacketRouterTest, IgnoresInboundRtpPackets) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kAudioReceiverSsrc, audio_sender());
  EXPECT_CALL(*audio_sender(), OnReceivedRtcpPacket(_, _)).Times(0);
  SimulatePacketArrivedNow(kUnexpectedEndpoint, kValidAudioRtpPacket);
  SimulatePacketArrivedNow(kRemoteEndpoint, kValidAudioRtpPacket);
  router()->OnSenderDestroyed(kAudioReceiverSsrc);
}

TEST_F(SenderPacketRouterTest, IgnoresInboundRtcpPacketsFromUnknownReceivers) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kAudioReceiverSsrc, audio_sender());
  const std::vector<uint8_t> rtcp_packet_not_for_me =
      MakeRtcpPacketWithAlternateReceiverSsrc(kValidAudioRtcpPacket,
                                              kAudioReceiverSsrc + 1);
  EXPECT_CALL(*audio_sender(), OnReceivedRtcpPacket(_, _)).Times(0);
  SimulatePacketArrivedNow(kUnexpectedEndpoint, rtcp_packet_not_for_me);
  SimulatePacketArrivedNow(kRemoteEndpoint, rtcp_packet_not_for_me);
  router()->OnSenderDestroyed(kAudioReceiverSsrc);
}

// Tests that the SenderPacketRouter forwards packets from Receivers to the
// appropriate Sender.
TEST_F(SenderPacketRouterTest, RoutesRTCPPacketsFromReceivers) {
  EXPECT_CALL(*env(), SendPacket(_, _)).Times(0);

  std::vector<uint8_t> video_rtcp_packet =
      MakeRtcpPacketWithAlternateReceiverSsrc(kValidAudioRtcpPacket,
                                              kVideoReceiverSsrc);

  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kAudioReceiverSsrc, audio_sender());

  // It should route a valid audio RTCP packet to the audio Sender, and ignore a
  // valid video RTCP packet (since the video Sender is not yet known to the
  // SenderPacketRouter).
  {
    Clock::time_point arrival_time{};
    std::vector<uint8_t> received_packet;
    EXPECT_CALL(*audio_sender(), OnReceivedRtcpPacket(_, _))
        .WillOnce([&](Clock::time_point when, ByteView packet) {
          arrival_time = when;
          received_packet.assign(packet.begin(), packet.end());
        });
    EXPECT_CALL(*video_sender(), OnReceivedRtcpPacket(_, _)).Times(0);

    const Clock::time_point expected_arrival_time = env()->now();
    SimulatePacketArrivedNow(kRemoteEndpoint, kValidAudioRtcpPacket);
    SimulatePacketArrivedNow(kRemoteEndpoint, video_rtcp_packet);

    Mock::VerifyAndClear(audio_sender());
    EXPECT_EQ(expected_arrival_time, arrival_time);
    EXPECT_THAT(received_packet, ElementsAreArray(kValidAudioRtcpPacket));

    Mock::VerifyAndClear(video_sender());
  }

  AdvanceClockAndRunTasks(seconds(1));

  // Register the video Sender with the router. Now, confirm audio RTCP packets
  // still go to the audio Sender and video RTCP packets go to the video Sender.
  router()->OnSenderCreated(kVideoReceiverSsrc, video_sender());
  {
    Clock::time_point audio_arrival_time{}, video_arrival_time{};
    std::vector<uint8_t> received_audio_packet, received_video_packet;
    EXPECT_CALL(*audio_sender(), OnReceivedRtcpPacket(_, _))
        .WillOnce([&](Clock::time_point when, ByteView packet) {
          audio_arrival_time = when;
          received_audio_packet.assign(packet.begin(), packet.end());
        });
    EXPECT_CALL(*video_sender(), OnReceivedRtcpPacket(_, _))
        .WillOnce([&](Clock::time_point when, ByteView packet) {
          video_arrival_time = when;
          received_video_packet.assign(packet.begin(), packet.end());
        });

    const Clock::time_point expected_audio_arrival_time = env()->now();
    SimulatePacketArrivedNow(kRemoteEndpoint, kValidAudioRtcpPacket);

    AdvanceClockAndRunTasks(milliseconds(11));

    const Clock::time_point expected_video_arrival_time = env()->now();
    SimulatePacketArrivedNow(kRemoteEndpoint, video_rtcp_packet);

    Mock::VerifyAndClear(audio_sender());
    EXPECT_EQ(expected_audio_arrival_time, audio_arrival_time);
    EXPECT_THAT(received_audio_packet, ElementsAreArray(kValidAudioRtcpPacket));

    Mock::VerifyAndClear(video_sender());
    EXPECT_EQ(expected_video_arrival_time, video_arrival_time);
    EXPECT_THAT(received_video_packet, ElementsAreArray(video_rtcp_packet));
  }

  router()->OnSenderDestroyed(kAudioReceiverSsrc);
  router()->OnSenderDestroyed(kVideoReceiverSsrc);
}

// Tests that the SenderPacketRouter schedules periodic RTCP packet sends,
// starting once the Sender requests the first RTCP send.
TEST_F(SenderPacketRouterTest, SchedulesPeriodicTransmissionOfRTCPPackets) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kAudioReceiverSsrc, audio_sender());

  constexpr int kNumIterations = 5;

  EXPECT_CALL(*audio_sender(), OnReceivedRtcpPacket(_, _)).Times(0);
  EXPECT_CALL(*audio_sender(), GetRtcpPacketForImmediateSend(_, _))
      .Times(kNumIterations)
      .WillRepeatedly(&MakeFakePacket);
  EXPECT_CALL(*audio_sender(), GetRtpPacketForImmediateSend(_, _)).Times(0);
  ON_CALL(*audio_sender(), GetRtpResumeTime())
      .WillByDefault(Return(SenderPacketRouter::kNever));

  // Capture every packet sent for analysis at the end of this test.
  std::vector<std::vector<uint8_t>> packets_sent;
  EXPECT_CALL(*env(), SendPacket(_, _))
      .WillRepeatedly([&](ByteView packet, PacketMetadata metadata) {
        packets_sent.emplace_back(packet.begin(), packet.end());
      });

  const Clock::time_point first_send_time = env()->now();
  router()->RequestRtcpSend(kAudioReceiverSsrc);
  RunTasksUntilIdle();  // The first RTCP packet should be sent immediately.
  for (int i = 1; i < kNumIterations; ++i) {
    AdvanceClockAndRunTasks(kRtcpReportInterval);
  }

  // Ensure each RTCP packet was sent and in-sequence.
  Mock::VerifyAndClear(env());
  ASSERT_EQ(kNumIterations, static_cast<int>(packets_sent.size()));
  for (int i = 0; i < kNumIterations; ++i) {
    const Clock::time_point expected_send_time =
        first_send_time + i * kRtcpReportInterval;
    EXPECT_EQ(expected_send_time, ParseTimestamp(packets_sent[i]));
  }

  router()->OnSenderDestroyed(kAudioReceiverSsrc);
}

// Tests that the SenderPacketRouter tells the Environment which RTP packets
// are retransmissions, so that they can be counted separately in statistics.
TEST_F(SenderPacketRouterTest, MarksRetransmittedRtpPacketsInMetadata) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kVideoReceiverSsrc, video_sender());

  std::vector<bool> retransmission_flags;
  EXPECT_CALL(*env(), SendPacket(_, _))
      .WillRepeatedly([&](ByteView packet, PacketMetadata metadata) {
        retransmission_flags.push_back(metadata.is_retransmission);
      });

  // The Sender provides two packets: a first send, then a retransmission.
  EXPECT_CALL(*video_sender(), GetRtpPacketForImmediateSend(_, _))
      .WillOnce(&MakeFakePacket)
      .WillOnce(&MakeFakePacket)
      .WillOnce(&ToEmptyPacketBuffer);
  EXPECT_CALL(*video_sender(), WasLastRtpPacketRetransmission())
      .WillOnce(Return(false))
      .WillOnce(Return(true));
  ON_CALL(*video_sender(), GetRtpResumeTime())
      .WillByDefault(Return(SenderPacketRouter::kNever));

  router()->RequestRtpSend(kVideoReceiverSsrc);
  RunTasksUntilIdle();

  EXPECT_THAT(retransmission_flags, testing::ElementsAre(false, true));

  router()->OnSenderDestroyed(kVideoReceiverSsrc);
}

// Tests that the SenderPacketRouter schedules RTP packet bursts from a single
// Sender.
TEST_F(SenderPacketRouterTest, SchedulesAndTransmitsRTPBursts) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  router()->OnSenderCreated(kVideoReceiverSsrc, video_sender());

  // Capture every packet sent for analysis at the end of this test.
  std::vector<std::vector<uint8_t>> packets_sent;
  EXPECT_CALL(*env(), SendPacket(_, _))
      .WillRepeatedly([&](ByteView packet, PacketMetadata metadata) {
        packets_sent.emplace_back(packet.begin(), packet.end());
      });

  // Simulate a typical video Sender RTP at-startup sending sequence: First, at
  // t=0ms, the Sender wants to send its large 10-packet key frame. This will
  // require four bursts, since only 3 packets can be sent per burst.
  //
  // While the first frame is being sent, a smaller 4-packet frame is enqueued,
  // and the Sender will want to start sending this immediately after the first
  // frame. Part of this second frame will be sent in the fourth burst, and the
  // rest in the fifth burst.
  //
  // After the fifth burst, the Sender will schedule a "kickstart packet" for
  // 25ms later. However, when the SenderPacketRouter later asks the Sender for
  // that packet, the Sender will change its mind and decide not to send
  // anything.
  //
  // At t=100ms, the next frame of video is enqueued in the Sender and it
  // requests that RTP sending resume for that. This is a small 1-packet frame.
  const Clock::time_point start_time = env()->now();
  int num_get_rtp_calls = 0;
  EXPECT_CALL(*video_sender(), GetRtpPacketForImmediateSend(_, _))
      .Times(14 + 2)
      .WillRepeatedly([&](Clock::time_point send_time, ByteBuffer buffer) {
        ++num_get_rtp_calls;

        // 14 packets are sent: The first through fourth bursts send three
        // packets each, and the fifth burst sends two.
        if (num_get_rtp_calls <= 14) {
          return MakeFakePacket(send_time, buffer);
        }

        // 2 "done signals" are then sent: One is at the end of the fifth
        // burst, one is for a "nothing to send" sixth burst.
        return ToEmptyPacketBuffer(send_time, buffer);
      });
  const Clock::time_point kickstart_time =
      start_time + 4 * kBurstInterval + milliseconds(25);
  int num_get_resume_calls = 0;
  EXPECT_CALL(*video_sender(), GetRtpResumeTime())
      .Times(4 + 1 + 1)
      .WillRepeatedly([&] {
        ++num_get_resume_calls;

        // After each of the first through fourth bursts, the Sender wants to
        // transmit more right away.
        if (num_get_resume_calls <= 4) {
          return env()->now();
        }

        // After the fifth burst, the Sender requests resuming for kickstart
        // later.
        if (num_get_resume_calls == 5) {
          return kickstart_time;
        }

        // After the sixth burst, the Sender pauses RTP sending indefinitely.
        return SenderPacketRouter::kNever;
      });
  router()->RequestRtpSend(kVideoReceiverSsrc);
  // Execute first burst.
  RunTasksUntilIdle();
  // Execute second through fifth bursts.
  for (int i = 1; i <= 4; ++i) {
    AdvanceClockAndRunTasks(kBurstInterval);
  }
  // Execute the sixth burst at the kickstart time.
  AdvanceClockAndRunTasks(kickstart_time - env()->now());
  Mock::VerifyAndClear(video_sender());

  // Now, resume RTP sending for one more 1-packet frame, and then pause RTP
  // sending again.
  EXPECT_CALL(*video_sender(), GetRtpPacketForImmediateSend(_, _))
      .WillOnce(&MakeFakePacket)        // Frame 2, only packet.
      .WillOnce(&ToEmptyPacketBuffer);  // Done for now.
  // After the seventh burst, the Sender pauses RTP sending again.
  EXPECT_CALL(*video_sender(), GetRtpResumeTime())
      .WillOnce(Return(SenderPacketRouter::kNever));
  // Advance to the resume time. Nothing should happen until RequestRtpSend() is
  // called.
  const Clock::time_point resume_time = start_time + milliseconds(100);
  AdvanceClockAndRunTasks(resume_time - env()->now());
  router()->RequestRtpSend(kVideoReceiverSsrc);
  // Execute seventh burst.
  RunTasksUntilIdle();
  // Run for one more second, but nothing should be happening since sending is
  // paused.
  AdvanceClockAndRunTasks(seconds(1));
  Mock::VerifyAndClear(video_sender());

  // Confirm 15 packets got sent and contain the expected data (which tracks
  // when they were sent).
  ASSERT_EQ(15, static_cast<int>(packets_sent.size()));
  Clock::time_point expected_time;
  int packet_idx = 0;
  // First burst through fourth burst.
  for (int burst_number = 0; burst_number < 4; ++burst_number) {
    expected_time = start_time + burst_number * kBurstInterval;
    EXPECT_EQ(expected_time, ParseTimestamp(packets_sent[packet_idx++]));
    EXPECT_EQ(expected_time, ParseTimestamp(packets_sent[packet_idx++]));
    EXPECT_EQ(expected_time, ParseTimestamp(packets_sent[packet_idx++]));
  }
  // Fifth burst.
  expected_time += kBurstInterval;
  EXPECT_EQ(expected_time, ParseTimestamp(packets_sent[packet_idx++]));
  EXPECT_EQ(expected_time, ParseTimestamp(packets_sent[packet_idx++]));
  // Seventh burst (sixth burst sent nothing).
  EXPECT_EQ(resume_time, ParseTimestamp(packets_sent[packet_idx++]));

  router()->OnSenderDestroyed(kVideoReceiverSsrc);
}

// Tests that the SenderPacketRouter schedules packet sends based on transmit
// prority: RTCP before RTP, and the audio Sender's packets before the video
// Sender's.
TEST_F(SenderPacketRouterTest, SchedulesAndTransmitsAccountingForPriority) {
  env()->set_remote_endpoint(kRemoteEndpoint);
  ASSERT_LT(ComparePriority(kAudioReceiverSsrc, kVideoReceiverSsrc), 0);
  router()->OnSenderCreated(kVideoReceiverSsrc, video_sender());
  router()->OnSenderCreated(kAudioReceiverSsrc, audio_sender());

  // Capture every packet sent for analysis at the end of this test.
  std::vector<std::vector<uint8_t>> packets_sent;
  EXPECT_CALL(*env(), SendPacket(_, _))
      .WillRepeatedly([&](ByteView packet, PacketMetadata metadata) {
        packets_sent.emplace_back(packet.begin(), packet.end());
      });

  // These indicate how often one packet will be sent from each Sender.
  constexpr Clock::duration kAudioRtpInterval = milliseconds(10);
  constexpr Clock::duration kVideoRtpInterval = milliseconds(33);

  // Note: The priority flags used in this test ('0'..'3') indicate
  // lowest-to-highest priority.
  EXPECT_CALL(*audio_sender(), GetRtcpPacketForImmediateSend(_, _))
      .WillRepeatedly([](Clock::time_point send_time, ByteBuffer buffer) {
        return MakeFakePacketWithFlag('3', send_time, buffer);
      });
  int num_audio_get_rtp_calls = 0;
  EXPECT_CALL(*audio_sender(), GetRtpPacketForImmediateSend(_, _))
      .WillRepeatedly([&](Clock::time_point send_time, ByteBuffer buffer) {
        // Alternate between returning a single packet and a "done for now"
        // signal.
        ++num_audio_get_rtp_calls;
        if (num_audio_get_rtp_calls % 2) {
          return MakeFakePacketWithFlag('1', send_time, buffer);
        }
        return buffer.subspan(0, 0);
      });
  EXPECT_CALL(*video_sender(), GetRtcpPacketForImmediateSend(_, _))
      .WillRepeatedly([](Clock::time_point send_time, ByteBuffer buffer) {
        return MakeFakePacketWithFlag('2', send_time, buffer);
      });
  int num_video_get_rtp_calls = 0;
  EXPECT_CALL(*video_sender(), GetRtpPacketForImmediateSend(_, _))
      .WillRepeatedly([&](Clock::time_point send_time, ByteBuffer buffer) {
        // Alternate between returning a single packet and a "done for now"
        // signal.
        ++num_video_get_rtp_calls;
        if (num_video_get_rtp_calls % 2) {
          return MakeFakePacketWithFlag('0', send_time, buffer);
        }
        return buffer.subspan(0, 0);
      });
  EXPECT_CALL(*audio_sender(), GetRtpResumeTime()).WillRepeatedly([&] {
    return env()->now() + kAudioRtpInterval;
  });
  EXPECT_CALL(*video_sender(), GetRtpResumeTime()).WillRepeatedly([&] {
    return env()->now() + kVideoRtpInterval;
  });

  // Request starting both RTCP and RTP sends for both Senders, in a random
  // order.
  router()->RequestRtcpSend(kVideoReceiverSsrc);
  router()->RequestRtpSend(kAudioReceiverSsrc);
  router()->RequestRtcpSend(kAudioReceiverSsrc);
  router()->RequestRtpSend(kVideoReceiverSsrc);

  // Run the SenderPacketRouter for 3 seconds.
  constexpr Clock::duration kSimulationDuration = seconds(3);
  constexpr Clock::duration kSimulationStepPeriod = milliseconds(1);
  const Clock::time_point start_time = env()->now();
  RunTasksUntilIdle();
  const Clock::time_point end_time = start_time + kSimulationDuration;
  while (env()->now() <= end_time) {
    AdvanceClockAndRunTasks(kSimulationStepPeriod);
  }

  // Examine the packets that were actually sent, and confirm that the priority
  // ordering was maintained.
  ASSERT_EQ(384, static_cast<int>(packets_sent.size()));
  // The very first packet sent should be an audio RTCP packet.
  EXPECT_EQ('3', ParseFlag(packets_sent[0]));
  EXPECT_EQ(start_time, ParseTimestamp(packets_sent[0]));
  // Scan the rest, checking that packets sent in the same burst (i.e., having
  // the same send timestamp) were sent in priority order.
  char last_priority_flag = '3';
  Clock::time_point last_timestamp = start_time;
  for (int i = 1; i < static_cast<int>(packets_sent.size()) &&
                  !testing::Test::HasFailure();
       ++i) {
    const char priority_flag = ParseFlag(packets_sent[i]);
    const Clock::time_point timestamp = ParseTimestamp(packets_sent[i]);
    EXPECT_LE(last_timestamp, timestamp) << "packet[" << i << ']';
    if (timestamp == last_timestamp) {
      EXPECT_GT(last_priority_flag, priority_flag) << "packet[" << i << ']';
    }
    last_priority_flag = priority_flag;
    last_timestamp = timestamp;
  }

  router()->OnSenderDestroyed(kVideoReceiverSsrc);
  router()->OnSenderDestroyed(kAudioReceiverSsrc);
}

class BatchCapturingEnvironment final : public Environment {
 public:
  struct CapturedBatch {
    std::vector<std::vector<uint8_t>> packets;
    std::vector<PacketMetadata> metadata;
  };

  BatchCapturingEnvironment(ClockNowFunctionPtr now_function,
                            TaskRunner& task_runner)
      : Environment(now_function, task_runner, IPEndpoint{}) {
    SetSocketStateForTesting(SocketState::kReady);
    set_remote_endpoint(kRemoteEndpoint);
  }
  ~BatchCapturingEnvironment() final = default;

  IPEndpoint GetBoundLocalEndpoint() const final {
    return IPEndpoint{IPAddress::kV4LoopbackAddress(), 12345};
  }

  void SendPacket(ByteView packet, PacketMetadata metadata) final {
    ++single_send_count_;
  }

  void SendPackets(std::span<const PacketWithMetadata> packets) final {
    CapturedBatch batch;
    batch.packets.reserve(packets.size());
    batch.metadata.reserve(packets.size());
    for (const PacketWithMetadata& packet : packets) {
      batch.packets.emplace_back(packet.content.begin(), packet.content.end());
      batch.metadata.push_back(packet.metadata);
    }
    batches_.push_back(std::move(batch));
  }

  int single_send_count() const { return single_send_count_; }
  const std::vector<CapturedBatch>& batches() const { return batches_; }

 private:
  int single_send_count_ = 0;
  std::vector<CapturedBatch> batches_;
};

TEST(SenderPacketRouterBatchTest,
     BatchesRtcpAndRtpPacketsInSingleSendPacketsCall) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  BatchCapturingEnvironment env(&FakeClock::now, task_runner);
  constexpr int kBurstLimit = 5;
  SenderPacketRouter router(env, kBurstLimit, kBurstInterval);

  testing::NiceMock<MockSender> audio_sender;
  testing::NiceMock<MockSender> video_sender;
  router.OnSenderCreated(kAudioReceiverSsrc, &audio_sender);
  router.OnSenderCreated(kVideoReceiverSsrc, &video_sender);

  ON_CALL(audio_sender, GetStreamType())
      .WillByDefault(Return(StreamType::kAudio));
  ON_CALL(video_sender, GetStreamType())
      .WillByDefault(Return(StreamType::kVideo));
  ON_CALL(audio_sender, GetRtpResumeTime())
      .WillByDefault(Return(SenderPacketRouter::kNever));
  ON_CALL(video_sender, GetRtpResumeTime())
      .WillByDefault(Return(SenderPacketRouter::kNever));

  EXPECT_CALL(audio_sender, GetRtcpPacketForImmediateSend(_, _))
      .WillOnce([](Clock::time_point send_time, ByteBuffer buffer) {
        return MakeFakePacketWithFlag('A', send_time, buffer);
      });
  EXPECT_CALL(audio_sender, GetLastRtpTimestamp())
      .WillRepeatedly(Return(RtpTimeTicks(100)));
  EXPECT_CALL(audio_sender, GetRtpPacketForImmediateSend(_, _))
      .WillOnce([](Clock::time_point send_time, ByteBuffer buffer) {
        return MakeFakePacketWithFlag('a', send_time, buffer);
      })
      .WillOnce(&ToEmptyPacketBuffer);
  EXPECT_CALL(audio_sender, WasLastRtpPacketRetransmission())
      .WillOnce(Return(false));

  EXPECT_CALL(video_sender, GetRtcpPacketForImmediateSend(_, _))
      .WillOnce([](Clock::time_point send_time, ByteBuffer buffer) {
        return MakeFakePacketWithFlag('V', send_time, buffer);
      });
  EXPECT_CALL(video_sender, GetLastRtpTimestamp())
      .WillOnce(Return(RtpTimeTicks(200)))
      .WillOnce(Return(RtpTimeTicks(210)))
      .WillOnce(Return(RtpTimeTicks(220)));
  EXPECT_CALL(video_sender, GetRtpPacketForImmediateSend(_, _))
      .WillOnce([](Clock::time_point send_time, ByteBuffer buffer) {
        return MakeFakePacketWithFlag('v', send_time, buffer);
      })
      .WillOnce([](Clock::time_point send_time, ByteBuffer buffer) {
        return MakeFakePacketWithFlag('r', send_time, buffer);
      });
  EXPECT_CALL(video_sender, WasLastRtpPacketRetransmission())
      .WillOnce(Return(false))
      .WillOnce(Return(true));

  router.RequestRtcpSend(kAudioReceiverSsrc);
  router.RequestRtcpSend(kVideoReceiverSsrc);
  router.RequestRtpSend(kAudioReceiverSsrc);
  router.RequestRtpSend(kVideoReceiverSsrc);
  task_runner.RunTasksUntilIdle();

  EXPECT_EQ(env.single_send_count(), 0);
  ASSERT_EQ(env.batches().size(), 1u);
  const auto& batch = env.batches()[0];
  ASSERT_EQ(batch.packets.size(), 5u);
  ASSERT_EQ(batch.metadata.size(), 5u);

  EXPECT_EQ(ParseFlag(batch.packets[0]), 'A');
  EXPECT_EQ(batch.metadata[0].stream_type, StreamType::kAudio);
  EXPECT_EQ(batch.metadata[0].rtp_timestamp, RtpTimeTicks(100));
  EXPECT_FALSE(batch.metadata[0].is_retransmission);

  EXPECT_EQ(ParseFlag(batch.packets[1]), 'V');
  EXPECT_EQ(batch.metadata[1].stream_type, StreamType::kVideo);
  EXPECT_EQ(batch.metadata[1].rtp_timestamp, RtpTimeTicks(200));
  EXPECT_FALSE(batch.metadata[1].is_retransmission);

  EXPECT_EQ(ParseFlag(batch.packets[2]), 'a');
  EXPECT_EQ(batch.metadata[2].stream_type, StreamType::kAudio);
  EXPECT_EQ(batch.metadata[2].rtp_timestamp, RtpTimeTicks(100));
  EXPECT_FALSE(batch.metadata[2].is_retransmission);

  EXPECT_EQ(ParseFlag(batch.packets[3]), 'v');
  EXPECT_EQ(batch.metadata[3].stream_type, StreamType::kVideo);
  EXPECT_EQ(batch.metadata[3].rtp_timestamp, RtpTimeTicks(210));
  EXPECT_FALSE(batch.metadata[3].is_retransmission);

  EXPECT_EQ(ParseFlag(batch.packets[4]), 'r');
  EXPECT_EQ(batch.metadata[4].stream_type, StreamType::kVideo);
  EXPECT_EQ(batch.metadata[4].rtp_timestamp, RtpTimeTicks(220));
  EXPECT_TRUE(batch.metadata[4].is_retransmission);

  router.OnSenderDestroyed(kAudioReceiverSsrc);
  router.OnSenderDestroyed(kVideoReceiverSsrc);
}

TEST(SenderPacketRouterBatchTest,
     GrowsBurstSlabWhenRtcpSendersExceedMaxPacketsPerBurst) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  BatchCapturingEnvironment env(&FakeClock::now, task_runner);
  constexpr int kSmallBurstLimit = 3;
  SenderPacketRouter router(env, kSmallBurstLimit, kBurstInterval);

  constexpr int kNumSenders = 5;
  std::vector<testing::NiceMock<MockSender>> senders(kNumSenders);
  for (int i = 0; i < kNumSenders; ++i) {
    const Ssrc ssrc = static_cast<Ssrc>(i + 1);
    router.OnSenderCreated(ssrc, &senders[i]);
    ON_CALL(senders[i], GetStreamType())
        .WillByDefault(Return(StreamType::kVideo));
    ON_CALL(senders[i], GetLastRtpTimestamp())
        .WillByDefault(Return(RtpTimeTicks(1000 + i)));
    ON_CALL(senders[i], GetRtpResumeTime())
        .WillByDefault(Return(SenderPacketRouter::kNever));
    const char flag = static_cast<char>('0' + i);
    EXPECT_CALL(senders[i], GetRtcpPacketForImmediateSend(_, _))
        .WillOnce([flag](Clock::time_point send_time, ByteBuffer buffer) {
          return MakeFakePacketWithFlag(flag, send_time, buffer);
        });
    router.RequestRtcpSend(ssrc);
  }

  task_runner.RunTasksUntilIdle();

  EXPECT_EQ(env.single_send_count(), 0);
  ASSERT_EQ(env.batches().size(), 1u);
  const auto& batch = env.batches()[0];
  ASSERT_EQ(batch.packets.size(), static_cast<size_t>(kNumSenders));
  ASSERT_EQ(batch.metadata.size(), static_cast<size_t>(kNumSenders));
  for (int i = 0; i < kNumSenders; ++i) {
    EXPECT_EQ(ParseFlag(batch.packets[i]), static_cast<char>('0' + i));
    EXPECT_EQ(batch.metadata[i].rtp_timestamp, RtpTimeTicks(1000 + i));
  }

  for (int i = 0; i < kNumSenders; ++i) {
    router.OnSenderDestroyed(static_cast<Ssrc>(i + 1));
  }
}

TEST_F(SenderPacketRouterTest, EnvironmentGetMaxPacketSizeRespectsIpVersion) {
  // Without a remote endpoint set, fall back to the local endpoint's family.
  testing::NiceMock<MockEnvironment> env_v4(&FakeClock::now, task_runner(),
                                            IPEndpoint::kAnyV4());
  EXPECT_EQ(kMaxRtpPacketSizeForIpv4UdpOnEthernet, env_v4.GetMaxPacketSize());

  testing::NiceMock<MockEnvironment> env_v6(&FakeClock::now, task_runner(),
                                            IPEndpoint::kAnyV6());
  EXPECT_EQ(kMaxRtpPacketSizeForIpv6UdpOnEthernet, env_v6.GetMaxPacketSize());

  // Once a remote endpoint is set, prefer its address family even if it
  // differs from the local fallback.
  env_v4.set_remote_endpoint(kRemoteEndpoint);
  EXPECT_EQ(kMaxRtpPacketSizeForIpv6UdpOnEthernet, env_v4.GetMaxPacketSize());

  // Clearing the remote endpoint falls back to the local endpoint's family.
  env_v6.set_remote_endpoint(IPEndpoint{{127, 0, 0, 1}, 2344});
  EXPECT_EQ(kMaxRtpPacketSizeForIpv4UdpOnEthernet, env_v6.GetMaxPacketSize());
  env_v6.set_remote_endpoint(IPEndpoint{});
  EXPECT_EQ(kMaxRtpPacketSizeForIpv6UdpOnEthernet, env_v6.GetMaxPacketSize());
}

}  // namespace
}  // namespace openscreen::cast
