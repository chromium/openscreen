// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/streaming/impl/receiver_impl.h"

#include <stdint.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cast/streaming/impl/compound_rtcp_builder.h"
#include "cast/streaming/impl/compound_rtcp_parser.h"
#include "cast/streaming/impl/frame_crypto.h"
#include "cast/streaming/impl/receiver_packet_router.h"
#include "cast/streaming/impl/rtcp_common.h"
#include "cast/streaming/impl/rtcp_session.h"
#include "cast/streaming/impl/rtp_defines.h"
#include "cast/streaming/impl/rtp_packetizer.h"
#include "cast/streaming/impl/sender_report_builder.h"
#include "cast/streaming/impl/statistics_common.h"
#include "cast/streaming/public/constants.h"
#include "cast/streaming/public/encoded_frame.h"
#include "cast/streaming/public/environment.h"
#include "cast/streaming/public/frame_trace_ids.h"
#include "cast/streaming/public/session_config.h"
#include "cast/streaming/rtp_time.h"
#include "cast/streaming/ssrc.h"
#include "cast/streaming/testing/flow_event_recorder.h"
#include "cast/streaming/testing/mock_environment.h"
#include "cast/streaming/testing/simple_socket_subscriber.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/api/time.h"
#include "platform/api/udp_socket.h"
#include "platform/base/byte_span.h"
#include "platform/base/error.h"
#include "platform/base/ip_address.h"
#include "platform/base/trivial_clock_traits.h"
#include "platform/base/udp_packet.h"
#include "platform/test/fake_clock.h"
#include "platform/test/fake_task_runner.h"
#include "testing/util/chrono_test_helpers.h"
#include "util/chrono_helpers.h"
#include "util/osp_logging.h"
#include "util/raw_ptr.h"
#include "util/raw_ref.h"

using testing::_;
using testing::AllOf;
using testing::AtLeast;
using testing::ElementsAre;
using testing::Ge;
using testing::Gt;
using testing::Le;
using testing::NiceMock;
using testing::Return;
using testing::SaveArg;

namespace openscreen::cast {

namespace {

// Receiver configuration.

constexpr Ssrc kSenderSsrc = 1;
constexpr Ssrc kReceiverSsrc = 2;
constexpr int kRtpTimebase = 48000;
constexpr milliseconds kTargetPlayoutDelay(100);
constexpr auto kAesKey =
    std::array<uint8_t, 16>{{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                             0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f}};
constexpr auto kCastIvMask =
    std::array<uint8_t, 16>{{0xf0, 0xe0, 0xd0, 0xc0, 0xb0, 0xa0, 0x90, 0x80,
                             0x70, 0x60, 0x50, 0x40, 0x30, 0x20, 0x10, 0x00}};

constexpr milliseconds kTargetPlayoutDelayChange(800);
// Additional configuration for the Sender.
constexpr RtpPayloadType kRtpPayloadType = RtpPayloadType::kVideoVp8;
constexpr int kMaxRtpPacketSize = 64;

// A simulated one-way network delay, and round-trip network delay.
constexpr auto kOneWayNetworkDelay = milliseconds(3);
constexpr auto kRoundTripNetworkDelay = 2 * kOneWayNetworkDelay;
static_assert(kRoundTripNetworkDelay < kTargetPlayoutDelay &&
                  kRoundTripNetworkDelay < kTargetPlayoutDelayChange,
              "Network delay must be smaller than target playout delay.");

// Mirrors ReceiverImpl::kNackFeedbackInterval.
constexpr milliseconds kNackFeedbackInterval(30);

// Mirror ReceiverImpl::kAudioAckInterval and ReceiverImpl::kPeriodicAckWindow.
constexpr milliseconds kAudioAckInterval(30);
constexpr milliseconds kPeriodicAckWindow(1000);

// An EncodedFrame for unit testing, one of a sequence of simulated frames, each
// of 10 ms duration. The first frame will be a key frame; and any later frames
// will be non-key, dependent on the prior frame. Frame 5 (the 6th frame in the
// zero-based sequence) will include a target playout delay change, an increase
// to 800 ms. Frames with different IDs will contain vary in their payload data
// size, but are always 3 or more packets' worth of data.
struct SimulatedFrame : public EncodedFrame {
  static constexpr milliseconds kFrameDuration = milliseconds(10);
  static constexpr milliseconds kTargetPlayoutDelayChange = milliseconds(800);

  static constexpr int kPlayoutChangeAtFrame = 5;

  SimulatedFrame(Clock::time_point first_frame_reference_time, int which) {
    frame_id = FrameId::first() + which;
    if (which == 0) {
      dependency = EncodedFrame::Dependency::kKeyFrame;
      referenced_frame_id = frame_id;
    } else {
      dependency = EncodedFrame::Dependency::kDependent;
      referenced_frame_id = frame_id - 1;
    }
    rtp_timestamp =
        GetRtpStartTime() +
        RtpTimeDelta::FromDuration(kFrameDuration * which, kRtpTimebase);
    reference_time = first_frame_reference_time + kFrameDuration * which;
    if (which == kPlayoutChangeAtFrame) {
      new_playout_delay = kTargetPlayoutDelayChange;
    }
    constexpr int kAdditionalBytesEachSuccessiveFrame = 3;
    buffer_.resize(3 * kMaxRtpPacketSize +
                   which * kAdditionalBytesEachSuccessiveFrame);
    for (size_t i = 0; i < buffer_.size(); ++i) {
      buffer_[i] = static_cast<uint8_t>(which + static_cast<int>(i));
    }
    data = buffer_;
  }

  static RtpTimeTicks GetRtpStartTime() {
    return RtpTimeTicks::FromTimeSinceOrigin(seconds(0), kRtpTimebase);
  }

  static milliseconds GetExpectedPlayoutDelay(int which) {
    return (which < kPlayoutChangeAtFrame) ? kTargetPlayoutDelay
                                           : kTargetPlayoutDelayChange;
  }

 private:
  std::vector<uint8_t> buffer_;
};

// static
constexpr milliseconds SimulatedFrame::kFrameDuration;
constexpr milliseconds SimulatedFrame::kTargetPlayoutDelayChange;
constexpr int SimulatedFrame::kPlayoutChangeAtFrame;

// Processes packets from the Receiver under test, as a real Sender might, and
// allows the unit tests to set expectations on events of interest to confirm
// proper behavior of the Receiver.
class MockSender : public CompoundRtcpParser::Client {
 public:
  MockSender(TaskRunner& task_runner, UdpSocket::Client* receiver)
      : task_runner_(task_runner),
        receiver_(receiver),
        sender_endpoint_{
            // Use a random IPv6 address in the range reserved for
            // "documentation purposes." Thus, the following is a fake address
            // that should be blocked by the OS (and all network packet
            // routers). But, these tests don't use real sockets, so...
            IPAddress::Parse("2001:db8:0d93:69c2:fd1a:49a6:a7c0:e8a6").value(),
            2344},
        rtcp_session_(kSenderSsrc, kReceiverSsrc, FakeClock::now()),
        sender_report_builder_(rtcp_session_),
        rtcp_parser_(rtcp_session_, *this),
        crypto_(kAesKey, kCastIvMask),
        rtp_packetizer_(kRtpPayloadType, kSenderSsrc, kMaxRtpPacketSize) {}

  ~MockSender() override = default;

  void set_max_feedback_frame_id(FrameId f) { max_feedback_frame_id_ = f; }

  // Called by the test procedures to generate a Sender Report containing the
  // given lip-sync timestamps, and send it to the Receiver. The caller must
  // spin the TaskRunner for the RTCP packet to be delivered to the Receiver.
  StatusReportId SendSenderReport(Clock::time_point reference_time,
                                  RtpTimeTicks rtp_timestamp) {
    // Generate the Sender Report RTCP packet.
    uint8_t buffer[kMaxRtpPacketSizeForIpv4UdpOnEthernet];
    RtcpSenderReport sender_report;
    sender_report.reference_time = reference_time;
    sender_report.rtp_timestamp = rtp_timestamp;
    const auto packet_and_report_id =
        sender_report_builder_.BuildPacket(sender_report, buffer);

    // Send the RTCP packet as a UdpPacket directly to the Receiver instance.
    UdpPacket packet_to_send(packet_and_report_id.first.begin(),
                             packet_and_report_id.first.end());
    packet_to_send.set_source(sender_endpoint_);
    task_runner_->PostTaskWithDelay(
        [receiver = receiver_, packet = std::move(packet_to_send)]() mutable {
          receiver->OnRead(nullptr, ErrorOr<UdpPacket>(std::move(packet)));
        },
        kOneWayNetworkDelay);

    return packet_and_report_id.second;
  }

  // Sets which frame is currently being sent by this MockSender. Test code must
  // call SendRtpPackets() to send the packets.
  void SetFrameBeingSent(const EncodedFrame& frame) {
    frame_being_sent_ = crypto_.Encrypt(frame);
  }

  // Returns a vector containing each packet ID once (of the current frame being
  // sent). `permutation` controls the sort order of the vector: zero will
  // provide all the packet IDs in order, and greater values will provide them
  // in a different, predictable order.
  std::vector<FramePacketId> GetAllPacketIds(int permutation = 0) {
    const int num_packets =
        rtp_packetizer_.ComputeNumberOfPackets(frame_being_sent_);
    OSP_CHECK_GT(num_packets, 0);
    std::vector<FramePacketId> ids;
    ids.reserve(num_packets);
    const FramePacketId last_packet_id =
        static_cast<FramePacketId>(num_packets - 1);
    for (FramePacketId packet_id = 0; packet_id <= last_packet_id;
         ++packet_id) {
      ids.push_back(packet_id);
    }
    for (int i = 0; i < permutation; ++i) {
      std::next_permutation(ids.begin(), ids.end());
    }
    return ids;
  }

  // Send the specified packets of the current frame being sent.
  void SendRtpPackets(const std::vector<FramePacketId>& packets_to_send) {
    uint8_t buffer[kMaxRtpPacketSize];
    for (FramePacketId packet_id : packets_to_send) {
      const auto span = rtp_packetizer_.GeneratePacket(
          frame_being_sent_, packet_id, ByteBuffer(buffer, kMaxRtpPacketSize));
      UdpPacket packet_to_send(span.begin(), span.end());
      packet_to_send.set_source(sender_endpoint_);
      task_runner_->PostTaskWithDelay(
          [receiver = receiver_, packet = std::move(packet_to_send)]() mutable {
            receiver->OnRead(nullptr, ErrorOr<UdpPacket>(std::move(packet)));
          },
          kOneWayNetworkDelay);
    }
  }

  // Called to process a packet from the Receiver.
  void OnPacketFromReceiver(ByteView packet) {
    EXPECT_TRUE(rtcp_parser_.Parse(packet, max_feedback_frame_id_));
  }

  // CompoundRtcpParser::Client implementation: Tests set expectations on these
  // mocks to confirm that the receiver is providing the right data to the
  // sender in its RTCP packets.
  MOCK_METHOD(void,
              OnReceiverReferenceTimeAdvanced,
              (Clock::time_point reference_time),
              (override));
  MOCK_METHOD(void,
              OnReceiverReport,
              (const RtcpReportBlock& receiver_report),
              (override));
  MOCK_METHOD(void,
              OnCastReceiverFrameLogMessages,
              (std::vector<RtcpReceiverFrameLogMessage> messages),
              (override));
  MOCK_METHOD(void, OnReceiverIndicatesPictureLoss, (), (override));
  MOCK_METHOD(void,
              OnReceiverCheckpoint,
              (FrameId frame_id, milliseconds playout_delay),
              (override));
  MOCK_METHOD(void,
              OnReceiverHasFrames,
              (std::vector<FrameId> acks),
              (override));
  MOCK_METHOD(void,
              OnReceiverIsMissingPackets,
              (std::vector<PacketNack> nacks),
              (override));

 private:
  const raw_ref<TaskRunner> task_runner_;
  const raw_ptr<UdpSocket::Client> receiver_;
  const IPEndpoint sender_endpoint_;
  RtcpSession rtcp_session_;
  SenderReportBuilder sender_report_builder_;
  CompoundRtcpParser rtcp_parser_;
  FrameCrypto crypto_;
  RtpPacketizer rtp_packetizer_;
  FrameId max_feedback_frame_id_ = FrameId::first() + kMaxUnackedFrames;

  EncryptedFrame frame_being_sent_;
};

class MockConsumer : public Receiver::Consumer {
 public:
  MOCK_METHOD(void, OnFramesReady, (size_t next_frame_buffer_size), (override));
};

struct ReceiverOptions {
  bool is_pli_enabled = true;
  bool allow_skipping = false;
  std::optional<std::chrono::milliseconds> receiver_proactive_pli_interval =
      std::nullopt;
  StreamType stream_type = StreamType::kUnknown;
};

class ReceiverTest : public testing::Test {
 public:
  ReceiverTest()
      : clock_(Clock::now()),
        task_runner_(clock_),
        env_(&FakeClock::now, task_runner_),
        packet_router_(env_),
        sender_(task_runner_, &env_) {
    ConstructReceiver();
  }

  ~ReceiverTest() override = default;

  void ConstructReceiver(ReceiverOptions options = {}) {
    receiver_.reset();
    SessionConfig config(
        kSenderSsrc, kReceiverSsrc, kRtpTimebase,
        /* .channels = */ 2, kTargetPlayoutDelay, kAesKey, kCastIvMask,
        /* .is_pli_enabled = */ options.is_pli_enabled, options.stream_type,
        /* .are_receiver_event_logs_enabled = */ true, options.allow_skipping);
    config.receiver_proactive_pli_interval =
        options.receiver_proactive_pli_interval;
    receiver_ =
        std::make_unique<ReceiverImpl>(env_, packet_router_, std::move(config));
    env_.SetSocketSubscriber(&socket_subscriber_);
    ON_CALL(env_, SendPacket(_, _))
        .WillByDefault([this](ByteView packet, PacketMetadata metadata) {
          task_runner_.PostTaskWithDelay(
              [sender = &sender_, copy_of_packet = std::vector<uint8_t>(
                                      packet.begin(), packet.end())]() mutable {
                sender->OnPacketFromReceiver(std::move(copy_of_packet));
              },
              kOneWayNetworkDelay);
        });
    receiver_->SetConsumer(&consumer_);
  }

  ReceiverImpl* receiver() { return receiver_.get(); }
  MockEnvironment* env() { return &env_; }
  FakeTaskRunner& task_runner() { return task_runner_; }
  MockSender* sender() { return &sender_; }
  MockConsumer* consumer() { return &consumer_; }

  Clock::time_point now() const { return clock_.now(); }
  void AdvanceClockAndRunTasks(Clock::duration delta) { clock_.Advance(delta); }
  void RunTasksUntilIdle() { task_runner_.RunTasksUntilIdle(); }

  // Sends the initial Sender Report with lip-sync timing information to
  // "unblock" the Receiver, and confirms the Receiver immediately replies with
  // a corresponding Receiver Report.
  void ExchangeInitialReportPackets(Clock::time_point start_time) {
    sender()->SendSenderReport(start_time, SimulatedFrame::GetRtpStartTime());
    AdvanceClockAndRunTasks(
        kOneWayNetworkDelay);  // Transmit report to Receiver.
    // The Receiver will immediately reply with a Receiver Report.
    EXPECT_CALL(*sender(),
                OnReceiverCheckpoint(FrameId::leader(), kTargetPlayoutDelay))
        .Times(1);
    AdvanceClockAndRunTasks(kOneWayNetworkDelay);  // Transmit reply to Sender.
    testing::Mock::VerifyAndClearExpectations(sender());
  }

  void ReceiveFrame(int frame_index,
                    Clock::time_point reference_time,
                    std::chrono::milliseconds playout_delay,
                    Clock::duration clock_advancement) {
    EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
    EXPECT_CALL(*sender(), OnReceiverCheckpoint(FrameId::first() + frame_index,
                                                playout_delay))
        .Times(1);
    sender()->SetFrameBeingSent(SimulatedFrame(reference_time, frame_index));
    sender()->SendRtpPackets(sender()->GetAllPacketIds());
    AdvanceClockAndRunTasks(clock_advancement);
    testing::Mock::VerifyAndClearExpectations(sender());
    testing::Mock::VerifyAndClearExpectations(consumer());
  }

  // Consume one frame from the Receiver, and verify that it is the same as the
  // `sent_frame`. Exception: The `reference_time` is the playout time on the
  // Receiver's end, while it refers to the capture time on the Sender's end.
  void ConsumeAndVerifyFrame(
      const SimulatedFrame& sent_frame,
      std::optional<milliseconds> expected_delay = std::nullopt) {
    SCOPED_TRACE(testing::Message() << "for frame " << sent_frame.frame_id);

    const std::optional<size_t> payload_size = receiver()->AdvanceToNextFrame();
    ASSERT_TRUE(payload_size.has_value());
    std::vector<uint8_t> buffer(*payload_size);
    EncodedFrame received_frame = receiver()->ConsumeNextFrame(buffer);

    const milliseconds playout_delay =
        expected_delay.value_or(SimulatedFrame::GetExpectedPlayoutDelay(
            sent_frame.frame_id - FrameId::first()));

    EXPECT_EQ(sent_frame.dependency, received_frame.dependency);
    EXPECT_EQ(sent_frame.frame_id, received_frame.frame_id);
    EXPECT_EQ(sent_frame.referenced_frame_id,
              received_frame.referenced_frame_id);
    EXPECT_EQ(sent_frame.rtp_timestamp, received_frame.rtp_timestamp);
    EXPECT_THAT(sent_frame.reference_time + kOneWayNetworkDelay +
                    playout_delay - expected_player_processing_time_,
                EqualsDuration(received_frame.reference_time));
    EXPECT_THAT(sent_frame.new_playout_delay,
                EqualsDuration(received_frame.new_playout_delay));
    EXPECT_THAT(sent_frame.data,
                testing::ElementsAreArray(received_frame.data));
  }

  // Consume zero or more frames from the Receiver, verifying that they are the
  // same as the SimulatedFrame that was sent.
  void ConsumeAndVerifyFrames(int first,
                              int last,
                              Clock::time_point start_time) {
    for (int i = first; i <= last; ++i) {
      ConsumeAndVerifyFrame(SimulatedFrame(start_time, i));
    }
  }

 protected:
  Clock::duration expected_player_processing_time_ =
      Receiver::kDefaultPlayerProcessingTime;

 private:
  FakeClock clock_;
  FakeTaskRunner task_runner_;
  testing::NiceMock<MockEnvironment> env_;
  ReceiverPacketRouter packet_router_;
  std::unique_ptr<ReceiverImpl> receiver_;
  testing::NiceMock<MockSender> sender_;
  testing::NiceMock<MockConsumer> consumer_;
  SimpleSubscriber socket_subscriber_;
};

// Tests that the Receiver processes RTCP packets correctly and sends RTCP
// reports at regular intervals.
TEST_F(ReceiverTest, ReceivesAndSendsRtcpPackets) {
  // Sender-side expectations, after the Receiver has processed the first Sender
  // Report.
  Clock::time_point receiver_reference_time{};
  EXPECT_CALL(*sender(), OnReceiverReferenceTimeAdvanced(_))
      .WillOnce(SaveArg<0>(&receiver_reference_time));
  RtcpReportBlock receiver_report;
  EXPECT_CALL(*sender(), OnReceiverReport(_))
      .WillOnce(SaveArg<0>(&receiver_report));
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::leader(), kTargetPlayoutDelay))
      .Times(1);

  // Have the MockSender send a Sender Report with lip-sync timing information.
  const Clock::time_point sender_reference_time = FakeClock::now();
  const RtpTimeTicks sender_rtp_timestamp =
      RtpTimeTicks::FromTimeSinceOrigin(seconds(1), kRtpTimebase);
  const StatusReportId sender_report_id =
      sender()->SendSenderReport(sender_reference_time, sender_rtp_timestamp);

  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);

  // Expect the MockSender got back a Receiver Report that includes its SSRC and
  // the last Sender Report ID.
  testing::Mock::VerifyAndClearExpectations(sender());
  EXPECT_EQ(kSenderSsrc, receiver_report.ssrc);
  EXPECT_EQ(sender_report_id, receiver_report.last_status_report_id);

  // Confirm the clock offset math: Since the Receiver and MockSender share the
  // same underlying FakeClock, the Receiver should be ahead of the Sender,
  // which reflects the simulated one-way network packet travel time (of the
  // Sender Report).
  //
  // Note: The offset can be affected by the lossy conversion when going to and
  // from the wire-format NtpTimestamps. See the unit tests in
  // ntp_time_unittest.cc for further discussion.
  constexpr auto kAllowedNtpRoundingError = microseconds(2);
  EXPECT_NEAR(to_microseconds(kOneWayNetworkDelay).count(),
              static_cast<double>(to_microseconds(receiver_reference_time -
                                                  sender_reference_time)
                                      .count()),
              kAllowedNtpRoundingError.count());

  // Without the Sender doing anything, the Receiver should continue providing
  // RTCP reports at regular intervals. Simulate three intervals of time,
  // verifying that the Receiver did send reports.
  Clock::time_point last_receiver_reference_time = receiver_reference_time;
  for (int i = 0; i < 3; ++i) {
    receiver_reference_time = Clock::time_point();
    EXPECT_CALL(*sender(), OnReceiverReferenceTimeAdvanced(_))
        .WillRepeatedly(SaveArg<0>(&receiver_reference_time));
    AdvanceClockAndRunTasks(kRtcpReportInterval);
    testing::Mock::VerifyAndClearExpectations(sender());
    EXPECT_LT(last_receiver_reference_time, receiver_reference_time);
    last_receiver_reference_time = receiver_reference_time;
  }
}

// Tests that the Receiver processes RTP packets, which might arrive in-order or
// out of order, but such that each frame is completely received in-order. Also,
// confirms that target playout delay changes are processed/applied correctly.
TEST_F(ReceiverTest, ReceivesFramesInOrder) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(10);
  for (int i = 0; i <= 9; ++i) {
    EXPECT_CALL(*sender(), OnReceiverCheckpoint(
                               FrameId::first() + i,
                               SimulatedFrame::GetExpectedPlayoutDelay(i)))
        .Times(1);
    EXPECT_CALL(*sender(), OnReceiverIsMissingPackets(_)).Times(0);

    sender()->SetFrameBeingSent(SimulatedFrame(start_time, i));
    // Send the frame's packets in-order half the time, out-of-order the other
    // half.
    const int permutation = (i % 2) ? i : 0;
    sender()->SendRtpPackets(sender()->GetAllPacketIds(permutation));

    AdvanceClockAndRunTasks(kRoundTripNetworkDelay);

    // The Receiver should immediately ACK once it has received all the RTP
    // packets to complete the frame.
    testing::Mock::VerifyAndClearExpectations(sender());

    // Advance to next frame transmission time.
    AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration -
                            kRoundTripNetworkDelay);
  }

  // When the Receiver has all of the frames and they are complete, it should
  // send out a low-frequency periodic RTCP "ping." Verify that there is one and
  // only one "ping" sent when the clock moves forward by one default report
  // interval during a period of inactivity.
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(FrameId::first() + 9,
                                              kTargetPlayoutDelayChange))
      .Times(1);
  AdvanceClockAndRunTasks(kRtcpReportInterval);
  testing::Mock::VerifyAndClearExpectations(sender());

  ConsumeAndVerifyFrames(0, 9, start_time);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
}

// Tests that the Receiver processes RTP packets, can receive frames out of
// order, and issues the appropriate ACK/NACK feedback to the Sender as it
// realizes what it has and what it's missing.
TEST_F(ReceiverTest, ReceivesFramesOutOfOrder) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // Send frames 3, 4, and 2. No NACKs expected yet.
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 3));
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 4));
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 2));
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);

  // Send frame 0. Now there's a hole (frame 1) between received frames, so
  // expect a NACK.
  EXPECT_CALL(*sender(), OnReceiverIsMissingPackets(ElementsAre(PacketNack{
                             FrameId::first() + 1, kAllPacketsLost})))
      .Times(1);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 0));
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());

  // Send frame 1. Now all frames up to 4 are complete. Expect a checkpoint
  // advancement, and also that the consumer is notified.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(AtLeast(1));
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 4, kTargetPlayoutDelay))
      .Times(1);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 1));
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());

  ConsumeAndVerifyFrames(0, 4, start_time);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
}

// Tests that the Receiver will respond to a key frame request from its client
// by sending a Picture Loss Indicator (PLI) to the Sender, and then will
// automatically stop sending the PLI once a key frame has been received.
TEST_F(ReceiverTest, RequestsKeyFrameToRectifyPictureLoss) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // Send and Receive three frames in-order, normally.
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);

    // Advance to next frame transmission time.
    AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration -
                            kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // Simulate the Consumer requesting a key frame after picture loss (e.g., a
  // decoder failure). Ensure the Sender is immediately notified.
  EXPECT_CALL(*sender(), OnReceiverIndicatesPictureLoss()).Times(1);
  receiver()->RequestKeyFrame();
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);  // Propagate request to Sender.
  testing::Mock::VerifyAndClearExpectations(sender());

  // The Sender sends another frame that is not a key frame and, upon receipt,
  // the Receiver should repeat its "cry" for a key frame.
  ReceiveFrame(3, start_time, kTargetPlayoutDelay,
               SimulatedFrame::kFrameDuration - kOneWayNetworkDelay);
  ConsumeAndVerifyFrames(3, 3, start_time);

  // Finally, the Sender responds to the PLI condition by sending a key frame.
  // Confirm the Receiver has stopped indicating picture loss after having
  // received the key frame.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 4, kTargetPlayoutDelay))
      .Times(1);
  EXPECT_CALL(*sender(), OnReceiverIndicatesPictureLoss()).Times(0);
  SimulatedFrame key_frame(start_time, 4);
  key_frame.dependency = EncodedFrame::Dependency::kKeyFrame;
  key_frame.referenced_frame_id = key_frame.frame_id;
  sender()->SetFrameBeingSent(key_frame);
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration);
  testing::Mock::VerifyAndClearExpectations(sender());
  testing::Mock::VerifyAndClearExpectations(consumer());

  // The client has not yet consumed the key frame, so any calls to
  // RequestKeyFrame() should not set the PLI condition again.
  EXPECT_CALL(*sender(), OnReceiverIndicatesPictureLoss()).Times(0);
  receiver()->RequestKeyFrame();
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());

  // After consuming the requested key frame, the client should be able to set
  // the PLI condition again with another RequestKeyFrame() call.
  ConsumeAndVerifyFrame(key_frame);
  EXPECT_CALL(*sender(), OnReceiverIndicatesPictureLoss()).Times(1);
  receiver()->RequestKeyFrame();
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

TEST_F(ReceiverTest, PLICanBeDisabled) {
  ConstructReceiver({.is_pli_enabled = false});

  EXPECT_CALL(*sender(), OnReceiverIndicatesPictureLoss()).Times(0);
  receiver()->RequestKeyFrame();
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that the Receiver will start dropping packets once its frame queue is
// full (i.e., when the consumer is not pulling them out of the queue). Since
// the Receiver will stop ACK'ing frames, the Sender will become stalled.
TEST_F(ReceiverTest, EatsItsFill) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // Send and Receive the maximum possible number of frames in-order, normally.
  for (int i = 0; i < kMaxUnackedFrames; ++i) {
    EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
    EXPECT_CALL(*sender(), OnReceiverCheckpoint(
                               FrameId::first() + i,
                               SimulatedFrame::GetExpectedPlayoutDelay(i)))
        .Times(1);
    sender()->SetFrameBeingSent(SimulatedFrame(start_time, i));
    sender()->SendRtpPackets(sender()->GetAllPacketIds());
    AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration);
    testing::Mock::VerifyAndClearExpectations(sender());
    testing::Mock::VerifyAndClearExpectations(consumer());
  }

  // Sending one more frame should be ignored. Over and over. None of the
  // feedback reports from the Receiver should indicate it is collecting packets
  // for future frames.
  int ignored_frame = kMaxUnackedFrames;
  for (int i = 0; i < 5; ++i) {
    EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
    EXPECT_CALL(*sender(),
                OnReceiverCheckpoint(FrameId::first() + (ignored_frame - 1),
                                     kTargetPlayoutDelayChange))
        .Times(AtLeast(0));
    EXPECT_CALL(*sender(), OnReceiverIsMissingPackets(_)).Times(0);
    sender()->SetFrameBeingSent(SimulatedFrame(start_time, ignored_frame));
    sender()->SendRtpPackets(sender()->GetAllPacketIds());
    AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration);
    testing::Mock::VerifyAndClearExpectations(sender());
    testing::Mock::VerifyAndClearExpectations(consumer());
  }

  // Consume only one frame, and confirm the Receiver allows only one frame more
  // to be received.
  ConsumeAndVerifyFrames(0, 0, start_time);
  int no_longer_ignored_frame = ignored_frame;
  ++ignored_frame;
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(AtLeast(1));
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + no_longer_ignored_frame,
                                   kTargetPlayoutDelayChange))
      .Times(AtLeast(1));
  EXPECT_CALL(*sender(), OnReceiverIsMissingPackets(_)).Times(0);
  // This frame should be received successfully.
  sender()->SetFrameBeingSent(
      SimulatedFrame(start_time, no_longer_ignored_frame));
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration);
  // This second frame should be ignored, however.
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, ignored_frame));
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration);
  testing::Mock::VerifyAndClearExpectations(sender());
  testing::Mock::VerifyAndClearExpectations(consumer());
}

// Tests that incomplete frames whose packet 0 is missing are dropped once a
// later independent key frame is complete and its playout deadline has passed,
// advancing the checkpoint past the skipped frames and delivering the key frame
// and subsequent frames.
TEST_F(ReceiverTest, DropsLateFrames) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // Before any packets have been sent/received, the Receiver should indicate no
  // frames are ready.
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());

  // Set a ridiculously-large estimated player processing time so that the logic
  // thinks every frame going to play out too late.
  receiver()->SetPlayerProcessingTime(seconds(3));
  expected_player_processing_time_ = seconds(3);

  // In this test there are eight frames total:
  //   - Frame 0: Key frame.
  //   - Frames 1-4: Non-key frames.
  //   - Frame 5: Non-key frame that contains a target playout delay change in
  //     packet 0 (which is never received, so the Receiver keeps
  //     `kTargetPlayoutDelay`).
  //   - Frame 6: Key frame.
  //   - Frame 7: Non-key frame.
  ASSERT_EQ(SimulatedFrame::kPlayoutChangeAtFrame, 5);
  SimulatedFrame frames[8] = {{start_time, 0}, {start_time, 1}, {start_time, 2},
                              {start_time, 3}, {start_time, 4}, {start_time, 5},
                              {start_time, 6}, {start_time, 7}};
  frames[6].dependency = EncodedFrame::Dependency::kKeyFrame;
  frames[6].referenced_frame_id = frames[6].frame_id;

  // Send just packet 1 (NOT packet 0) of all the frames. The Receiver should
  // never notify the consumer via the callback, nor report that any frames are
  // ready, because none of the frames have been completely received.
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::leader(), kTargetPlayoutDelay))
      .Times(AtLeast(0));
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(Gt(FrameId::leader()), _))
      .Times(0);
  for (int i = 0; i <= 7; ++i) {
    sender()->SetFrameBeingSent(frames[i]);
    // Assumption: There are at least three packets in each frame, else the test
    // is not exercising the logic meaningfully.
    ASSERT_LE(size_t{3}, sender()->GetAllPacketIds().size());
    sender()->SendRtpPackets({FramePacketId{1}});
    AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration);
  }
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());

  // Send all the packets of Frame 6 (the second key frame) and Frame 7.
  // Because Frame 6's playout deadline has already passed (due to the 3-second
  // player processing time), the Receiver skips the incomplete Frames 0-5 even
  // though their packet 0 was never received, notifies the consumer, and
  // advances the checkpoint past Frame 7 with `kTargetPlayoutDelay`.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 7, kTargetPlayoutDelay))
      .Times(1);
  for (int i = 6; i <= 7; ++i) {
    sender()->SetFrameBeingSent(frames[i]);
    sender()->SendRtpPackets(sender()->GetAllPacketIds());
  }
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  ConsumeAndVerifyFrame(frames[6], kTargetPlayoutDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  // After consuming Frame 6, the Receiver knows Frame 7 is also available and
  // should have scheduled an immediate task to notify the Consumer of this.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());

  // Now consume Frame 7. This shouldn't trigger any further checkpoint
  // advancement.
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  ConsumeAndVerifyFrame(frames[7], kTargetPlayoutDelay);
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that when incomplete prior frames have packet 0 received (including a
// target playout delay change on Frame 5), they are dropped once late and the
// new playout delay is applied to the subsequent key frame and reported in the
// checkpoint.
TEST_F(ReceiverTest, DropsLateFramesWithKnownCaptureTimeAndPlayoutDelayChange) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // Set a large estimated player processing time so every frame is already
  // late.
  receiver()->SetPlayerProcessingTime(seconds(3));
  expected_player_processing_time_ = seconds(3);

  ASSERT_EQ(SimulatedFrame::kPlayoutChangeAtFrame, 5);
  SimulatedFrame frames[8] = {{start_time, 0}, {start_time, 1}, {start_time, 2},
                              {start_time, 3}, {start_time, 4}, {start_time, 5},
                              {start_time, 6}, {start_time, 7}};
  frames[6].dependency = EncodedFrame::Dependency::kKeyFrame;
  frames[6].referenced_frame_id = frames[6].frame_id;

  // Send only packet 0 of Frames 0-5 so that each frame stays incomplete while
  // having `estimated_capture_time` populated (and Frame 5 records
  // `kTargetPlayoutDelayChange`).
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::leader(), kTargetPlayoutDelay))
      .Times(AtLeast(0));
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(Gt(FrameId::leader()), _))
      .Times(0);
  for (int i = 0; i <= 5; ++i) {
    sender()->SetFrameBeingSent(frames[i]);
    ASSERT_LE(size_t{3}, sender()->GetAllPacketIds().size());
    sender()->SendRtpPackets({FramePacketId{0}});
    AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration);
  }
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());

  // Send all packets of Frame 6 (key frame) and Frame 7. Because Frames 0-5
  // have known capture times and are late, the Receiver drops them, delivers
  // Frame 6, and advances the checkpoint past Frame 7 with
  // `kTargetPlayoutDelayChange` from Frame 5.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(FrameId::first() + 7,
                                              kTargetPlayoutDelayChange))
      .Times(1);
  for (int i = 6; i <= 7; ++i) {
    sender()->SetFrameBeingSent(frames[i]);
    sender()->SendRtpPackets(sender()->GetAllPacketIds());
  }
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  ConsumeAndVerifyFrame(frames[6], kTargetPlayoutDelayChange);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());

  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  ConsumeAndVerifyFrame(frames[7], kTargetPlayoutDelayChange);
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());
}

TEST_F(ReceiverTest, DropsLateFramesWithSkipping) {
  ConstructReceiver({.allow_skipping = true});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // Before any packets have been sent/received, the Receiver should indicate no
  // frames are ready.
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());

  // Set a ridiculously-large estimated player processing time so that the logic
  // thinks every frame going to play out too late.
  receiver()->SetPlayerProcessingTime(seconds(3));
  expected_player_processing_time_ = seconds(3);

  // In this test there are eight frames total:
  //   - Frame 0: Key frame.
  //   - Frames 1-4: Non-key frames.
  //   - Frame 5: Non-key frame that contains a target playout delay change.
  //   - Frame 6: Key frame.
  //   - Frame 7: Non-key frame.
  ASSERT_EQ(SimulatedFrame::kPlayoutChangeAtFrame, 5);
  SimulatedFrame frames[8] = {{start_time, 0}, {start_time, 1}, {start_time, 2},
                              {start_time, 3}, {start_time, 4}, {start_time, 5},
                              {start_time, 6}, {start_time, 7}};
  frames[6].dependency = EncodedFrame::Dependency::kKeyFrame;
  frames[6].referenced_frame_id = frames[6].frame_id;

  // Send just packet 1 (NOT packet 0) of all the frames. The Receiver should
  // never notify the consumer via the callback, nor report that any frames are
  // ready, because none of the frames have been completely received.
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::leader(), kTargetPlayoutDelay))
      .Times(AtLeast(0));
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(Gt(FrameId::leader()), _))
      .Times(0);
  for (int i = 0; i <= 7; ++i) {
    sender()->SetFrameBeingSent(frames[i]);
    // Assumption: There are at least three packets in each frame, else the test
    // is not exercising the logic meaningfully.
    ASSERT_LE(size_t{3}, sender()->GetAllPacketIds().size());
    sender()->SendRtpPackets({FramePacketId{1}});
    AdvanceClockAndRunTasks(SimulatedFrame::kFrameDuration);
  }
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());

  // Send all the packets of Frame 6 (the second key frame) and Frame 7.
  // Under two-pass logic, the Receiver will drop every prior frame and skip
  // ahead to Frame 6, because Frame 6 is an independent key frame and is
  // complete, preventing head-of-line blocking from the older incomplete frames
  // (even though their packet 0 is missing, meaning their
  // estimated_capture_time is unset).
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 7, kTargetPlayoutDelay))
      .Times(1);
  for (int i = 6; i <= 7; ++i) {
    sender()->SetFrameBeingSent(frames[i]);
    sender()->SendRtpPackets(sender()->GetAllPacketIds());
  }
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);

  // Note: Consuming Frame 6 will trigger the checkpoint advancement, since the
  // call to AdvanceToNextFrame() contains the frame skipping/dropping logic.
  ConsumeAndVerifyFrame(frames[6], kTargetPlayoutDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  // After consuming Frame 6, the Receiver knows Frame 7 is also available and
  // should have scheduled an immediate task to notify the Consumer of this.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());

  // Now consume Frame 7. This shouldn't trigger any further checkpoint
  // advancement.
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  ConsumeAndVerifyFrame(frames[7], kTargetPlayoutDelay);
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that when an earlier frame has zero packets received (e.g., completely
// lost or canceled at the sender) and a later independent keyframe arrives, the
// Receiver waits until the later frame's playout deadline before skipping the
// missing frame, rather than deadlocking indefinitely.
TEST_F(ReceiverTest, SkipsUnreceivedFrameAfterLaterFramePlayoutDeadline) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame frame0(start_time, 0);
  SimulatedFrame frame2(start_time, 2);
  frame2.dependency = EncodedFrame::Dependency::kKeyFrame;
  frame2.referenced_frame_id = frame2.frame_id;

  // Receive and consume Frame 0.
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(frame0);

  // Frame 1 has 0 packets received. Completely receive Frame 2 (independent
  // keyframe). The Receiver must not skip Frame 1 prematurely before Frame 2's
  // playout deadline.
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(frame0.frame_id, kTargetPlayoutDelay))
      .Times(AtLeast(0));
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(Gt(frame0.frame_id), _)).Times(0);
  sender()->SetFrameBeingSent(frame2);
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());

  // Advance up to 1 ms before Frame 2's playout deadline. Still waiting for
  // Frame 1 via NACK.
  const Clock::time_point frame2_deadline =
      frame2.reference_time + kOneWayNetworkDelay + kTargetPlayoutDelay -
      Receiver::kDefaultPlayerProcessingTime;
  ASSERT_GT(frame2_deadline, now());
  AdvanceClockAndRunTasks(frame2_deadline - now() - milliseconds(1));
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  // Advance to Frame 2's playout deadline (plus one-way delay for the RTCP
  // checkpoint to arrive at the Sender). The Receiver notifies the consumer,
  // skips Frame 1, delivers Frame 2, and advances the checkpoint past Frame 2.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(frame2.frame_id, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(milliseconds(1) + kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  ConsumeAndVerifyFrame(frame2);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
}

// Tests that when multiple consecutive earlier frames have zero packets
// received and a later independent keyframe arrives, the Receiver waits until
// the later frame's playout deadline before skipping all missing frames and
// consuming the keyframe.
TEST_F(ReceiverTest,
       SkipsMultipleConsecutiveUnreceivedFramesAfterLaterFrameDeadline) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame frame0(start_time, 0);
  SimulatedFrame frame3(start_time, 3);
  frame3.dependency = EncodedFrame::Dependency::kKeyFrame;
  frame3.referenced_frame_id = frame3.frame_id;

  // Receive and consume Frame 0.
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(frame0);

  // Frames 1 and 2 have 0 packets received. Completely receive Frame 3
  // (independent keyframe). The Receiver must not skip Frames 1 and 2
  // prematurely before Frame 3's playout deadline.
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(frame0.frame_id, kTargetPlayoutDelay))
      .Times(AtLeast(0));
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(Gt(frame0.frame_id), _)).Times(0);
  sender()->SetFrameBeingSent(frame3);
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());

  // Advance up to 1 ms before Frame 3's playout deadline. Still waiting for
  // Frames 1 and 2 via NACK.
  const Clock::time_point frame3_deadline =
      frame3.reference_time + kOneWayNetworkDelay + kTargetPlayoutDelay -
      Receiver::kDefaultPlayerProcessingTime;
  ASSERT_GT(frame3_deadline, now());
  AdvanceClockAndRunTasks(frame3_deadline - now() - milliseconds(1));
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  // Advance to Frame 3's playout deadline (plus one-way delay for the RTCP
  // checkpoint to arrive at the Sender). The Receiver notifies the consumer,
  // skips Frames 1 and 2, delivers Frame 3, and advances the checkpoint past
  // Frame 3.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 3, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(milliseconds(1) + kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  ConsumeAndVerifyFrame(frame3);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
}

// Tests that when Frame 1 has zero packets received, Frame 2 is a dependent
// frame with packet 0 received, and Frame 3 is a complete keyframe, the
// Receiver waits until Frame 2's playout deadline and then skips both Frame 1
// and Frame 2 to deliver Frame 3 (before Frame 3's playout deadline).
TEST_F(ReceiverTest, SkipsUnreceivedFrameUsingDependentLaterFrameDeadline) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame frame0(start_time, 0);
  const SimulatedFrame frame2(start_time, 2);
  ASSERT_EQ(frame2.dependency, EncodedFrame::Dependency::kDependent);
  SimulatedFrame frame3(start_time, 3);
  frame3.dependency = EncodedFrame::Dependency::kKeyFrame;
  frame3.referenced_frame_id = frame3.frame_id;

  // Receive and consume Frame 0.
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(frame0);

  // Frame 1 has 0 packets received. Receive packet 0 of dependent Frame 2 and
  // all packets of keyframe Frame 3. The Receiver must not skip prematurely
  // before Frame 2's playout deadline.
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(frame0.frame_id, kTargetPlayoutDelay))
      .Times(AtLeast(0));
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(Gt(frame0.frame_id), _)).Times(0);
  sender()->SetFrameBeingSent(frame2);
  sender()->SendRtpPackets({FramePacketId{0}});
  sender()->SetFrameBeingSent(frame3);
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());

  // Advance up to 1 ms before Frame 2's playout deadline. Still waiting for
  // Frame 1 via NACK.
  const Clock::time_point frame2_deadline =
      frame2.reference_time + kOneWayNetworkDelay + kTargetPlayoutDelay -
      Receiver::kDefaultPlayerProcessingTime;
  const Clock::time_point frame3_deadline =
      frame3.reference_time + kOneWayNetworkDelay + kTargetPlayoutDelay -
      Receiver::kDefaultPlayerProcessingTime;
  ASSERT_GT(frame2_deadline, now());
  ASSERT_LT(frame2_deadline, frame3_deadline);
  AdvanceClockAndRunTasks(frame2_deadline - now() - milliseconds(1));
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  // Advance to Frame 2's playout deadline (still before Frame 3's deadline),
  // then advance one-way delay for the RTCP checkpoint to arrive at the Sender.
  // The Receiver notifies the consumer, skips both Frame 1 and Frame 2,
  // delivers Frame 3, and advances the checkpoint to Frame 3.
  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(1);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(frame3.frame_id, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(milliseconds(1));
  ASSERT_LT(now(), frame3_deadline);
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  ConsumeAndVerifyFrame(frame3);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
}

// Tests that if a completely unreceived earlier frame arrives before a later
// independent keyframe's playout deadline, the Receiver delivers the earlier
// frame in order without dropping it.
TEST_F(ReceiverTest,
       DeliversDelayedFrameInOrderBeforeLaterFramePlayoutDeadline) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame frame0(start_time, 0);
  const SimulatedFrame frame1(start_time, 1);
  SimulatedFrame frame2(start_time, 2);
  frame2.dependency = EncodedFrame::Dependency::kKeyFrame;
  frame2.referenced_frame_id = frame2.frame_id;

  // Receive and consume Frame 0.
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(frame0);

  // Frame 1 is initially missing; Frame 2 arrives completely.
  EXPECT_CALL(*consumer(), OnFramesReady(_)).Times(0);
  sender()->SetFrameBeingSent(frame2);
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
  testing::Mock::VerifyAndClearExpectations(consumer());

  // Before Frame 2's playout deadline, Frame 1 arrives. Both Frame 1 and
  // Frame 2 should be delivered in order without dropping Frame 1.
  const Clock::time_point frame2_deadline =
      frame2.reference_time + kOneWayNetworkDelay + kTargetPlayoutDelay -
      Receiver::kDefaultPlayerProcessingTime;
  ASSERT_LT(now() + kRoundTripNetworkDelay, frame2_deadline);

  EXPECT_CALL(*consumer(), OnFramesReady(Gt(0))).Times(AtLeast(1));
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(frame2.frame_id, kTargetPlayoutDelay))
      .Times(1);
  sender()->SetFrameBeingSent(frame1);
  sender()->SendRtpPackets(sender()->GetAllPacketIds());
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(consumer());
  testing::Mock::VerifyAndClearExpectations(sender());

  ConsumeAndVerifyFrame(frame1);
  ConsumeAndVerifyFrame(frame2);
  EXPECT_FALSE(receiver()->AdvanceToNextFrame().has_value());
}

// Tests that the Receiver schedules and reschedules periodic NACK feedback at
// kNackFeedbackInterval (30 ms) when incomplete frames exist in the queue,
// rather than waiting for kRtcpReportInterval (500 ms).
TEST_F(ReceiverTest, SendsPeriodicNacksForIncompleteFrames) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // Send only packet 0 of Frame 0 so that Frame 0 is incomplete in the queue.
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 0));
  const std::vector<FramePacketId> all_packets = sender()->GetAllPacketIds();
  ASSERT_GE(all_packets.size(), 3u);
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kOneWayNetworkDelay);

  // Build expected missing packet list (packets 1..N-1 of Frame 0).
  std::vector<PacketNack> expected_nacks;
  for (size_t i = 1; i < all_packets.size(); ++i) {
    expected_nacks.push_back(
        PacketNack{FrameId::first(), static_cast<FramePacketId>(i)});
  }

  // The Receiver should send NACK feedback after kNackFeedbackInterval (30 ms),
  // overriding the 500 ms keepalive scheduled by ExchangeInitialReportPackets()
  // (interval == 0), and continue re-arming at kNackFeedbackInterval inside
  // SendRtcp() on subsequent intervals (interval == 1, 2).
  for (int interval = 0; interval < 3; ++interval) {
    EXPECT_CALL(*sender(), OnReceiverIsMissingPackets(expected_nacks)).Times(1);
    AdvanceClockAndRunTasks(kNackFeedbackInterval + (interval == 0
                                                         ? kOneWayNetworkDelay
                                                         : milliseconds(0)));
    testing::Mock::VerifyAndClearExpectations(sender());
  }
}

// Tests that a re-transmitted packet for a frame that was already ACKed and
// consumed makes an audio Receiver re-send its checkpoint promptly, rather than
// on the next kRtcpReportInterval (500 ms) keepalive. A Sender re-transmits
// such a packet when it never got the ACK, and it may hold back new frames
// until then.
TEST_F(ReceiverTest, ReAcksPromptlyWhenPacketArrivesForConsumedFrame) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // Wait past the periodic ACK window so the Receiver is back on the
  // kRtcpReportInterval keepalive.
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(testing::AtLeast(1));
  AdvanceClockAndRunTasks(kPeriodicAckWindow + kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());

  // No RTCP packets are expected for a while, well short of the keepalive.
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  AdvanceClockAndRunTasks(kRtcpReportInterval / 4);
  testing::Mock::VerifyAndClearExpectations(sender());

  // Re-transmit a packet of Frame 1, as if the Sender missed the ACK.
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 1));
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that a redundant packet (e.g., a Sender's KICKSTART packet) for the
// latest frame makes an audio Receiver re-send its checkpoint promptly, even
// when all frames are complete and none are incomplete.
TEST_F(ReceiverTest, ReAcksPromptlyOnRedundantPacketForLatestCompleteFrame) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }

  // Wait past the periodic ACK window so the Receiver is back on the
  // kRtcpReportInterval keepalive.
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(testing::AtLeast(1));
  AdvanceClockAndRunTasks(kPeriodicAckWindow + kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());

  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  AdvanceClockAndRunTasks(kRtcpReportInterval / 4);
  testing::Mock::VerifyAndClearExpectations(sender());

  // Re-send the last packet of Frame 2, which is how a Sender kickstarts.
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 2));
  sender()->SendRtpPackets({sender()->GetAllPacketIds().back()});
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that a burst of packets for already-ACKed frames keeps re-ACKs and
// periodic ACKs bounded (at most one of each per kNackFeedbackInterval), and
// that the Receiver returns to the kRtcpReportInterval keepalive once the
// periodic ACK window expires after the burst ends.
TEST_F(ReceiverTest, RateLimitsReAcksForBurstOfPacketsForAckedFrames) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // Wait past the periodic ACK window so the burst starts from keepalive.
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(testing::AtLeast(1));
  AdvanceClockAndRunTasks(kPeriodicAckWindow + kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());
  AdvanceClockAndRunTasks(kRtcpReportInterval / 4);

  std::vector<Clock::time_point> ack_times;
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .WillRepeatedly(
          [&](FrameId, milliseconds) { ack_times.push_back(now()); });

  // Re-send a packet for one of the frames every millisecond for 100 ms.
  constexpr int kBurstPackets = 100;
  const Clock::time_point burst_start = now();
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 2));
  for (int i = 0; i < kBurstPackets; ++i) {
    sender()->SendRtpPackets({FramePacketId{0}});
    AdvanceClockAndRunTasks(milliseconds(1));
  }
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());

  ASSERT_FALSE(ack_times.empty());
  EXPECT_LE(ack_times.front() - burst_start, kRoundTripNetworkDelay);
  // At most one re-ACK and one periodic ACK per kNackFeedbackInterval: no
  // three RTCP packets within one interval.
  for (size_t i = 2; i < ack_times.size(); ++i) {
    EXPECT_GE(ack_times[i] - ack_times[i - 2], kNackFeedbackInterval);
  }
  EXPECT_LE(ack_times.size(),
            2 * (1 + static_cast<size_t>(milliseconds(kBurstPackets) /
                                         kNackFeedbackInterval)));

  // After the periodic ACK window expires, only the keepalive follows.
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(testing::AtLeast(1));
  AdvanceClockAndRunTasks(kPeriodicAckWindow + kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());

  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  AdvanceClockAndRunTasks(kRtcpReportInterval - 2 * kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(2 * kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that a packet for an already-ACKed frame arriving within
// kNackFeedbackInterval of the last feedback RTCP packet does not trigger an
// immediate re-ACK (the ACK just sent is likely still in flight to the Sender).
TEST_F(ReceiverTest, IgnoresPacketForConsumedFrameWithinRateLimit) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // Re-transmit shortly after Frame 2's ACK, well within kNackFeedbackInterval.
  // No immediate re-ACK is sent; only the scheduled periodic ACK follows.
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 1));
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kAudioAckInterval - kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());

  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(2 * kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that the same holds after the periodic ACKs have stopped: a packet for
// an already-ACKed frame arriving just after the kRtcpReportInterval keepalive
// does not schedule a re-ACK, so only the next keepalive follows.
TEST_F(ReceiverTest, IgnoresPacketForConsumedFrameJustAfterKeepalive) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // Run past the periodic ACKs until the first keepalive arrives.
  int acks = 0;
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .WillRepeatedly([&](FrameId, milliseconds) { ++acks; });
  AdvanceClockAndRunTasks(kPeriodicAckWindow + kAudioAckInterval);
  acks = 0;
  for (int i = 0; i < 1000 && acks == 0; ++i) {
    AdvanceClockAndRunTasks(milliseconds(1));
  }
  testing::Mock::VerifyAndClearExpectations(sender());
  ASSERT_EQ(acks, 1);

  // Re-transmit a packet of Frame 1 right away, within kNackFeedbackInterval
  // of the keepalive.
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 1));
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kRtcpReportInterval / 2);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that a video Receiver does not re-ACK packets for already-ACKed frames.
TEST_F(ReceiverTest, VideoReceiverIgnoresPacketForConsumedFrame) {
  ConstructReceiver({.stream_type = StreamType::kVideo});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  AdvanceClockAndRunTasks(kRtcpReportInterval / 4);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 1));
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay + kNackFeedbackInterval);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that an audio Receiver re-sends its checkpoint every kAudioAckInterval
// while audio is flowing, even when no frame completes. A Sender that holds
// new frames until it gets an ACK then recovers from a lost ACK within one
// interval, rather than waiting for a re-transmit or the 500 ms keepalive.
TEST_F(ReceiverTest, SendsPeriodicAcksWhileAudioIsFlowing) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }

  std::vector<Clock::time_point> ack_times;
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .WillRepeatedly(
          [&](FrameId, milliseconds) { ack_times.push_back(now()); });
  AdvanceClockAndRunTasks(kRtcpReportInterval / 2);
  testing::Mock::VerifyAndClearExpectations(sender());

  ASSERT_GE(
      ack_times.size(),
      static_cast<size_t>(kRtcpReportInterval / 2 / kAudioAckInterval) - 1);
  for (size_t i = 1; i < ack_times.size(); ++i) {
    EXPECT_EQ(ack_times[i] - ack_times[i - 1], kAudioAckInterval);
  }
}

// Tests that an audio Receiver stops the periodic ACKs once no packets have
// arrived for kPeriodicAckWindow, and goes back to the kRtcpReportInterval
// keepalive.
TEST_F(ReceiverTest, ReturnsToKeepaliveWhenAudioStops) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // The last packet arrived kOneWayNetworkDelay ago. Periodic ACKs continue
  // through the window, and one more goes out just after it.
  int periodic_acks = 0;
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .WillRepeatedly([&](FrameId, milliseconds) { ++periodic_acks; });
  AdvanceClockAndRunTasks(kPeriodicAckWindow + kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());
  EXPECT_GE(periodic_acks, kPeriodicAckWindow / kAudioAckInterval - 1);

  // Then only the keepalive, kRtcpReportInterval after the last periodic ACK.
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  AdvanceClockAndRunTasks(kRtcpReportInterval - 2 * kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(2 * kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that a video Receiver does not send periodic ACKs: with no packets for
// already-ACKed frames, it sends only the kRtcpReportInterval keepalive.
TEST_F(ReceiverTest, VideoReceiverSendsNoPeriodicAcks) {
  ConstructReceiver({.stream_type = StreamType::kVideo});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  AdvanceClockAndRunTasks(kRtcpReportInterval - kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(2 * kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that a periodic ACK does not count against the kNackFeedbackInterval
// rate limit: a packet for an already-ACKed frame that arrives just after a
// periodic ACK is still re-ACKed at once. Otherwise, the periodic ACKs sent
// into an outage would delay the first feedback after it.
TEST_F(ReceiverTest, PeriodicAcksDoNotDelayReAcks) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // One periodic ACK goes out.
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());

  // Re-transmit a packet of Frame 1 shortly after, as if the Sender missed the
  // ACK. The re-ACK arrives one round trip later, well before the next
  // periodic ACK would.
  AdvanceClockAndRunTasks(kAudioAckInterval / 6);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 1));
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that a periodic ACK does not delay the first NACK either: when a
// packet of a newer frame arrives just after a periodic ACK, revealing a
// missing frame, the NACK goes out at once rather than kNackFeedbackInterval
// after the periodic ACK.
TEST_F(ReceiverTest, PeriodicAcksDoNotDelayNacks) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // One periodic ACK goes out.
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  AdvanceClockAndRunTasks(kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());

  // Frame 4 arrives shortly after, but Frame 3 never did. The NACK for Frame 3
  // arrives one round trip later, well before the next periodic ACK would.
  AdvanceClockAndRunTasks(kAudioAckInterval / 6);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  EXPECT_CALL(*sender(),
              OnReceiverIsMissingPackets(testing::Contains(
                  PacketNack{FrameId::first() + 3, kAllPacketsLost})))
      .Times(1);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 4));
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that when feedback is needed before an already-scheduled periodic ACK
// (ScheduleNackFeedback() keeps the earlier timer), that RTCP packet is sent as
// feedback and counts against the kNackFeedbackInterval rate limit: a packet
// for an already-ACKed frame arriving just after it is not re-ACKed at once.
TEST_F(ReceiverTest, PeriodicAckTurnedIntoFeedbackCountsAgainstRateLimit) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);

  // Frame 2's ACK went out a half round trip ago, so a periodic ACK is due
  // kAudioAckInterval after it. The first packet of the multi-packet Frame 3
  // needs NACK feedback no earlier than that, so the periodic ACK timer is
  // kept, and sends the NACKs.
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 3));
  ASSERT_GE(sender()->GetAllPacketIds().size(), 2u);
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .Times(1);
  EXPECT_CALL(*sender(), OnReceiverIsMissingPackets(_)).Times(1);
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kAudioAckInterval);
  testing::Mock::VerifyAndClearExpectations(sender());

  // A re-transmit of Frame 1 arrives a round trip later: within the rate limit
  // of that feedback, so nothing goes out until the next NACK interval.
  EXPECT_CALL(*sender(), OnReceiverCheckpoint(_, _)).Times(0);
  EXPECT_CALL(*sender(), OnReceiverIsMissingPackets(_)).Times(0);
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 1));
  sender()->SendRtpPackets({FramePacketId{0}});
  AdvanceClockAndRunTasks(kNackFeedbackInterval - 2 * kRoundTripNetworkDelay);
  testing::Mock::VerifyAndClearExpectations(sender());
}

// Tests that periodic ACKs and re-ACKs together stay bounded during a burst of
// packets for already-ACKed frames: at most one of each per
// kNackFeedbackInterval.
TEST_F(ReceiverTest, RateLimitsReAcksAlongsidePeriodicAcks) {
  ConstructReceiver({.stream_type = StreamType::kAudio});
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);
  for (int i = 0; i <= 2; ++i) {
    ReceiveFrame(i, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  }
  ConsumeAndVerifyFrames(0, 2, start_time);
  AdvanceClockAndRunTasks(kAudioAckInterval / 2);

  std::vector<Clock::time_point> ack_times;
  EXPECT_CALL(*sender(),
              OnReceiverCheckpoint(FrameId::first() + 2, kTargetPlayoutDelay))
      .WillRepeatedly(
          [&](FrameId, milliseconds) { ack_times.push_back(now()); });
  constexpr int kBurstPackets = 100;
  sender()->SetFrameBeingSent(SimulatedFrame(start_time, 2));
  for (int i = 0; i < kBurstPackets; ++i) {
    sender()->SendRtpPackets({FramePacketId{0}});
    AdvanceClockAndRunTasks(milliseconds(1));
  }
  testing::Mock::VerifyAndClearExpectations(sender());

  for (size_t i = 2; i < ack_times.size(); ++i) {
    EXPECT_GE(ack_times[i] - ack_times[i - 2], kNackFeedbackInterval);
  }
  EXPECT_LE(ack_times.size(),
            2 * (1 + static_cast<size_t>(milliseconds(kBurstPackets) /
                                         kNackFeedbackInterval)));
}

// Verifies that a playout event is correctly reported to the sender.
TEST_F(ReceiverTest, ReportsFrameAckAndPacketReceivedEvents) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame kFrame(start_time, 0);

  // Intercept the playout event logs sent to the sender.
  std::vector<RtcpReceiverFrameLogMessage> logs;
  EXPECT_CALL(*sender(), OnCastReceiverFrameLogMessages(_))
      .WillRepeatedly([&](std::vector<RtcpReceiverFrameLogMessage> new_logs) {
        logs.insert(logs.end(), new_logs.begin(), new_logs.end());
      });

  // Send a frame, and consume it.
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(kFrame);
  AdvanceClockAndRunTasks(kRtcpReportInterval);

  ASSERT_EQ(logs.size(), 1u);
  const auto& frame_log = logs[0];
  EXPECT_EQ(frame_log.rtp_timestamp, kFrame.rtp_timestamp);
  ASSERT_EQ(frame_log.messages.size(), 6u);

  // We should have gotten five valid packet received messages.
  for (int i = 0; i < 5; ++i) {
    const auto& message = frame_log.messages[i];
    EXPECT_EQ(message.type, StatisticsEvent::Type::kPacketReceived);
    EXPECT_THAT(message.delay, EqualsDuration(milliseconds(0)));
    EXPECT_THAT(message.timestamp,
                EqualsDuration(start_time + milliseconds(9)));
  }

  // And one frame acknowledgement.
  EXPECT_EQ(frame_log.messages[5].type, StatisticsEvent::Type::kFrameAckSent);
  EXPECT_THAT(frame_log.messages[5].delay, EqualsDuration(milliseconds(0)));
  EXPECT_THAT(frame_log.messages[5].timestamp,
              EqualsDuration(start_time + milliseconds(9)));
}

// Verifies that a late playout event is correctly reported to the sender, with
// the delay measured relative to the frame's target playout time.
TEST_F(ReceiverTest, ReportPlayoutEvent) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame kPlayedOutFrame(start_time, 0);

  // Send a frame, and consume it.
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(kPlayedOutFrame);

  // Intercept the playout event logs sent to the sender.
  std::vector<RtcpReceiverFrameLogMessage> logs;
  EXPECT_CALL(*sender(), OnCastReceiverFrameLogMessages(_))
      .WillRepeatedly([&](std::vector<RtcpReceiverFrameLogMessage> new_logs) {
        logs.insert(logs.end(), new_logs.begin(), new_logs.end());
      });

  // Play out the frame 20 ms after its target playout time. The Receiver
  // estimates the capture time as the reference time plus the one-way network
  // delay.
  constexpr milliseconds kLateness(20);
  const Clock::time_point target_playout_time = kPlayedOutFrame.reference_time +
                                                kOneWayNetworkDelay +
                                                kTargetPlayoutDelay;
  AdvanceClockAndRunTasks(target_playout_time + kLateness - now());
  const Clock::time_point playout_time = now();
  receiver()->ReportPlayoutEvent(kPlayedOutFrame.frame_id,
                                 kPlayedOutFrame.rtp_timestamp, playout_time);
  AdvanceClockAndRunTasks(kRtcpReportInterval + kOneWayNetworkDelay);

  ASSERT_EQ(logs.size(), 1u);

  // Only check out the log for the frame playout event.
  const auto& frame_log = logs[0];
  EXPECT_EQ(frame_log.rtp_timestamp, kPlayedOutFrame.rtp_timestamp);
  ASSERT_EQ(frame_log.messages.size(), 1u);
  const auto& event_log1 = frame_log.messages[0];
  EXPECT_EQ(event_log1.type, StatisticsEvent::Type::kFramePlayedOut);
  EXPECT_THAT(event_log1.delay, EqualsDuration(kLateness));
  EXPECT_THAT(event_log1.timestamp, EqualsDuration(playout_time));
}

// Verifies that the reported delay uses the target playout delay in effect for
// each played-out frame, including changes communicated by the Sender.
TEST_F(ReceiverTest, ReportPlayoutEventUsesTargetPlayoutDelayOfFrame) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // The Receiver requires frames in order, so receive and consume every frame
  // up to and including the one that changes the target playout delay.
  for (int i = 0; i <= SimulatedFrame::kPlayoutChangeAtFrame; ++i) {
    ReceiveFrame(i, start_time, SimulatedFrame::GetExpectedPlayoutDelay(i),
                 kRoundTripNetworkDelay);
    ConsumeAndVerifyFrame(SimulatedFrame(start_time, i));
  }
  const SimulatedFrame kOldDelayFrame(
      start_time, SimulatedFrame::kPlayoutChangeAtFrame - 1);
  const SimulatedFrame kNewDelayFrame(start_time,
                                      SimulatedFrame::kPlayoutChangeAtFrame);

  const auto target_playout_time = [](const SimulatedFrame& frame) {
    return frame.reference_time + kOneWayNetworkDelay +
           SimulatedFrame::GetExpectedPlayoutDelay(frame.frame_id -
                                                   FrameId::first());
  };

  std::vector<RtcpReceiverFrameLogMessage> logs;
  EXPECT_CALL(*sender(), OnCastReceiverFrameLogMessages(_))
      .WillRepeatedly([&](std::vector<RtcpReceiverFrameLogMessage> new_logs) {
        logs.insert(logs.end(), new_logs.begin(), new_logs.end());
      });

  const auto reported_delay = [&](const SimulatedFrame& frame) {
    for (const auto& frame_log : logs) {
      if (frame_log.rtp_timestamp == frame.rtp_timestamp &&
          frame_log.messages.size() == 1u &&
          frame_log.messages[0].type ==
              StatisticsEvent::Type::kFramePlayedOut) {
        return std::optional<Clock::duration>(frame_log.messages[0].delay);
      }
    }
    return std::optional<Clock::duration>();
  };

  // Play out both frames at the same time, after the old target playout delay
  // but before the new one. Only the frame using the old delay is late.
  constexpr milliseconds kLateness(20);
  AdvanceClockAndRunTasks(target_playout_time(kOldDelayFrame) + kLateness -
                          now());
  receiver()->ReportPlayoutEvent(kOldDelayFrame.frame_id,
                                 kOldDelayFrame.rtp_timestamp, now());
  receiver()->ReportPlayoutEvent(kNewDelayFrame.frame_id,
                                 kNewDelayFrame.rtp_timestamp, now());
  AdvanceClockAndRunTasks(kRtcpReportInterval + kOneWayNetworkDelay);

  ASSERT_EQ(logs.size(), 2u);
  ASSERT_TRUE(reported_delay(kOldDelayFrame));
  EXPECT_THAT(*reported_delay(kOldDelayFrame), EqualsDuration(kLateness));
  ASSERT_TRUE(reported_delay(kNewDelayFrame));
  EXPECT_THAT(*reported_delay(kNewDelayFrame), EqualsDuration(milliseconds(0)));
  logs.clear();

  // Play out the frame using the new delay after its target playout time.
  AdvanceClockAndRunTasks(target_playout_time(kNewDelayFrame) + kLateness -
                          now());
  receiver()->ReportPlayoutEvent(kNewDelayFrame.frame_id,
                                 kNewDelayFrame.rtp_timestamp, now());
  AdvanceClockAndRunTasks(kRtcpReportInterval + kOneWayNetworkDelay);

  ASSERT_EQ(logs.size(), 1u);
  ASSERT_TRUE(reported_delay(kNewDelayFrame));
  EXPECT_THAT(*reported_delay(kNewDelayFrame), EqualsDuration(kLateness));
}

#if defined(ENABLE_TRACE_LOGGING)
// Tests that the Receiver emits the frame lifecycle flow events using flow IDs
// namespaced by the sender SSRC: The completion of the frame is recorded on the
// Sender's RTP-keyed flow, and the Receiver's own FrameId-keyed flow runs from
// completion through playout.
TEST_F(ReceiverTest, EmitsFrameLifecycleFlowEvents) {
  FlowEventRecorder recorder;

  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame kFrame(start_time, 0);
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(kFrame);
  const Clock::time_point playout_time = now();
  ASSERT_TRUE(receiver()
                  ->ReportPlayoutEvent(kFrame.frame_id, kFrame.rtp_timestamp,
                                       playout_time)
                  .ok());

  const TraceId rtp_flow_id =
      GetRtpTimestampFlowId(kSenderSsrc, kFrame.rtp_timestamp);
  const TraceId frame_flow_id = GetFrameIdFlowId(kSenderSsrc, kFrame.frame_id);

  EXPECT_THAT(recorder.NamesFor(rtp_flow_id),
              ElementsAre("Frame.Complete.Rtp"));
  EXPECT_THAT(recorder.NamesFor(frame_flow_id),
              ElementsAre("Frame.Complete", "Frame.Ready", "Frame.Consumed",
                          "Frame.PlayedOut"));

  // No flow events should have been emitted with any other flow ID (e.g., a
  // raw, un-namespaced FrameId).
  for (const FlowEventRecorder::Event& event : recorder.events()) {
    EXPECT_TRUE(event.flow_id == rtp_flow_id || event.flow_id == frame_flow_id)
        << event.name << " has unexpected flow ID " << event.flow_id;
  }

  // The RTP-keyed and FrameId-keyed completion events are emitted at the same
  // time, so that the two flows can be joined.
  const std::vector<FlowEventRecorder::Event> rtp_events =
      recorder.EventsFor(rtp_flow_id);
  const std::vector<FlowEventRecorder::Event> frame_events =
      recorder.EventsFor(frame_flow_id);
  ASSERT_EQ(1u, rtp_events.size());
  ASSERT_LE(4u, frame_events.size());
  EXPECT_EQ(rtp_events.front().time, frame_events.front().time);
  EXPECT_EQ(FlowType::kFlowBegin, frame_events.front().type);
  EXPECT_EQ(FlowType::kFlowEnd, frame_events.back().type);
  EXPECT_EQ(playout_time, frame_events.back().time);
}
#endif  // defined(ENABLE_TRACE_LOGGING)

// This test ensures that frames played ahead of schedule are reported
// accurately, without causing any errors.
TEST_F(ReceiverTest, ReportPlayoutEventTooEarly) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame kPlayedOutFrame(start_time, 0);
  // Send a frame, and consume it.
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(kPlayedOutFrame);

  // Intercept the playout event logs sent to the sender. The frame is played
  // out before its target playout time, so it is not late.
  EXPECT_CALL(*sender(), OnCastReceiverFrameLogMessages(_))
      .WillOnce([&](std::vector<RtcpReceiverFrameLogMessage> logs) {
        ASSERT_EQ(logs.size(), 1u);
        const auto& frame_log = logs[0];
        EXPECT_EQ(frame_log.rtp_timestamp, kPlayedOutFrame.rtp_timestamp);
        ASSERT_EQ(frame_log.messages.size(), 1u);

        EXPECT_EQ(frame_log.messages[0].type,
                  StatisticsEvent::Type::kFramePlayedOut);
        EXPECT_THAT(frame_log.messages[0].delay,
                    EqualsDuration(milliseconds(0)));
        EXPECT_THAT(frame_log.messages[0].timestamp,
                    EqualsDuration(start_time + milliseconds(62)));
      });

  AdvanceClockAndRunTasks(milliseconds(50));
  receiver()->ReportPlayoutEvent(kPlayedOutFrame.frame_id,
                                 kPlayedOutFrame.rtp_timestamp, now());
  AdvanceClockAndRunTasks(kRtcpReportInterval + kOneWayNetworkDelay);
}

// Verifies that reporting a playout event for a frame that is too old
// results in a specific error.
TEST_F(ReceiverTest, ReportPlayoutEventForTooOldFrame) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  // Send and consume kMaxUnackedFrames + 1 frames.
  for (int i = 0; i < kMaxUnackedFrames + 1; ++i) {
    sender()->SetFrameBeingSent(SimulatedFrame(start_time, i));
    sender()->SendRtpPackets(sender()->GetAllPacketIds());
    AdvanceClockAndRunTasks(kRoundTripNetworkDelay);
    const std::optional<size_t> payload_size = receiver()->AdvanceToNextFrame();
    ASSERT_TRUE(payload_size.has_value());

    std::vector<uint8_t> buffer(*payload_size);
    receiver()->ConsumeNextFrame(buffer);
  }

  // Now, try to report a playout event for the first frame, which is now too
  // old.
  const SimulatedFrame kTooOldFrame(start_time, 0);
  const Error error = receiver()->ReportPlayoutEvent(
      kTooOldFrame.frame_id, kTooOldFrame.rtp_timestamp, now());
  EXPECT_EQ(error.code(), Error::Code::kParameterOutOfRange);
}

// This test verifies that when the calculated playout delay is negative (i.e.,
// the frame is played out before its target playout time), it is correctly
// reported as zero (adjusting for the clock offset and network delay).
TEST_F(ReceiverTest, ReportPlayoutEventWithZeroDelay) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  const SimulatedFrame kPlayedOutFrame(start_time, 0);

  // Send a frame, and consume it.
  ReceiveFrame(0, start_time, kTargetPlayoutDelay, kRoundTripNetworkDelay);
  ConsumeAndVerifyFrame(kPlayedOutFrame);

  // Intercept the playout event logs sent to the sender.
  EXPECT_CALL(*sender(), OnCastReceiverFrameLogMessages(_))
      .WillOnce([&](std::vector<RtcpReceiverFrameLogMessage> logs) {
        ASSERT_EQ(logs.size(), 1u);
        const auto& frame_log = logs[0];
        EXPECT_EQ(frame_log.rtp_timestamp, kPlayedOutFrame.rtp_timestamp);
        ASSERT_EQ(frame_log.messages.size(), 1u);

        const auto& event_log1 = frame_log.messages[0];
        EXPECT_EQ(event_log1.type, StatisticsEvent::Type::kFramePlayedOut);

        EXPECT_THAT(event_log1.delay, EqualsDuration(milliseconds(0)));
        EXPECT_THAT(event_log1.timestamp,
                    EqualsDuration(start_time + 2 * kRoundTripNetworkDelay));
      });

  receiver()->ReportPlayoutEvent(kPlayedOutFrame.frame_id,
                                 kPlayedOutFrame.rtp_timestamp, now());
  AdvanceClockAndRunTasks(kRtcpReportInterval + kOneWayNetworkDelay);
}

TEST_F(ReceiverTest, CapsRtcpPacketSizeToIpv6Limit) {
  const Clock::time_point start_time = FakeClock::now();
  ExchangeInitialReportPackets(start_time);

  std::vector<size_t> sent_packet_sizes;
  ON_CALL(*env(), SendPacket(_, _))
      .WillByDefault([&](ByteView packet, PacketMetadata) {
        sent_packet_sizes.push_back(packet.size());
        task_runner().PostTaskWithDelay(
            [sender = sender(), copy_of_packet = std::vector<uint8_t>(
                                    packet.begin(), packet.end())]() mutable {
              sender->OnPacketFromReceiver(std::move(copy_of_packet));
            },
            kOneWayNetworkDelay);
      });

  // Deliver 9 incomplete frames (each missing packet 1) sized so receiver
  // event logs exactly fill the 1452-byte IPv6 RTCP limit after frame 7 (8
  // RR + 20 RRTR + 64 CastFeedback + 12 ReceiverLog header + 7 * 172 + 144 =
  // 1452), while frame 8 (20 bytes) would fit only under the larger 1472-byte
  // IPv4 limit. This avoids mid-frame log truncation while proving `SendRtcp()`
  // resized `rtcp_buffer_` from the initial IPv4 default to IPv6.
  constexpr int kMaxPayloadPerPacket =
      kMaxRtpPacketSize - RtpPacketizer::kMaxRtpHeaderSize;
  constexpr int kReceivedPacketsPerFrame[] = {41, 41, 41, 41, 41,
                                              41, 41, 34, 3};
  for (int i = 0; i < 9; ++i) {
    const int total_packets = kReceivedPacketsPerFrame[i] + 1;
    std::vector<uint8_t> payload(total_packets * kMaxPayloadPerPacket);
    std::vector<FramePacketId> packets_with_gap;
    packets_with_gap.reserve(kReceivedPacketsPerFrame[i]);
    packets_with_gap.push_back(0);
    for (int p = 2; p < total_packets; ++p) {
      packets_with_gap.push_back(static_cast<FramePacketId>(p));
    }

    EncodedFrame frame;
    frame.frame_id = FrameId::first() + i;
    frame.dependency = i == 0 ? EncodedFrame::Dependency::kKeyFrame
                              : EncodedFrame::Dependency::kDependent;
    frame.referenced_frame_id = i == 0 ? frame.frame_id : (frame.frame_id - 1);
    frame.rtp_timestamp = SimulatedFrame::GetRtpStartTime() +
                          RtpTimeDelta::FromDuration(
                              SimulatedFrame::kFrameDuration * i, kRtpTimebase);
    frame.reference_time = start_time + SimulatedFrame::kFrameDuration * i;
    frame.data = payload;

    sender()->SetFrameBeingSent(frame);
    sender()->SendRtpPackets(packets_with_gap);
  }

  AdvanceClockAndRunTasks(kOneWayNetworkDelay);
  AdvanceClockAndRunTasks(milliseconds(30) + kOneWayNetworkDelay);

  ASSERT_FALSE(sent_packet_sizes.empty());
  bool saw_exact_ipv6_packet = false;
  for (size_t size : sent_packet_sizes) {
    EXPECT_LE(size, static_cast<size_t>(kMaxRtpPacketSizeForIpv6UdpOnEthernet));
    if (size == static_cast<size_t>(kMaxRtpPacketSizeForIpv6UdpOnEthernet)) {
      saw_exact_ipv6_packet = true;
    }
  }
  EXPECT_TRUE(saw_exact_ipv6_packet);
}

}  // namespace
}  // namespace openscreen::cast
