// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/channel/heartbeat_namespace_handler.h"

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cast/common/channel/message_chunker.h"
#include "cast/common/channel/message_util.h"
#include "cast/common/channel/proto/cast_channel.pb.h"
#include "cast/common/channel/testing/fake_cast_socket.h"
#include "cast/common/channel/testing/mock_socket_error_handler.h"
#include "cast/common/channel/virtual_connection_router.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/api/time.h"
#include "platform/base/error.h"
#include "platform/test/fake_clock.h"
#include "platform/test/fake_task_runner.h"
#include "platform/test/mock_tls_connection.h"
#include "util/chrono_helpers.h"
#include "util/json/json_serialization.h"
#include "util/json/json_value.h"
#include "util/raw_ptr.h"

namespace openscreen::cast {
namespace {

using ::testing::_;
using ::testing::Return;

proto::CastMessage MakeHeartbeatMessage(std::string source_id,
                                        std::string destination_id,
                                        std::string payload) {
  proto::CastMessage message =
      MakeSimpleUTF8Message(kHeartbeatNamespace, std::move(payload));
  message.set_source_id(std::move(source_id));
  message.set_destination_id(std::move(destination_id));
  return message;
}

class HeartbeatNamespaceHandlerTest : public ::testing::Test {
 protected:
  HeartbeatNamespaceHandlerTest() : heartbeat_handler_(router_) {
    socket_ = socket_pair_.socket.get();
    router_.TakeSocket(&mock_error_handler_, std::move(socket_pair_.socket));
    EXPECT_CALL(socket_pair_.mock_peer_client, OnMessage(_, _))
        .WillRepeatedly([this](CastSocket*, proto::CastMessage message) {
          peer_received_messages_.push_back(std::move(message));
        });
  }

  MockSocketErrorHandler mock_error_handler_;
  VirtualConnectionRouter router_;
  HeartbeatNamespaceHandler heartbeat_handler_;
  FakeCastSocketPair socket_pair_;
  raw_ptr<CastSocket> socket_ = nullptr;
  std::vector<proto::CastMessage> peer_received_messages_;
};

TEST_F(HeartbeatNamespaceHandlerTest, RepliesPongWithSwappedEndpointIds) {
  const Error result = socket_pair_.peer_socket->Send(MakeHeartbeatMessage(
      kPlatformReceiverId, kPlatformSenderId, R"({"type":"PING"})"));
  ASSERT_TRUE(result.ok()) << result;

  ASSERT_EQ(1u, peer_received_messages_.size());
  const proto::CastMessage& reply = peer_received_messages_[0];
  EXPECT_EQ(kPlatformSenderId, reply.source_id());
  EXPECT_EQ(kPlatformReceiverId, reply.destination_id());
  EXPECT_EQ(kHeartbeatNamespace, reply.namespace_());
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(reply));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(json::Parse(R"({"type":"PONG"})").value(), parsed.value());
}

TEST_F(HeartbeatNamespaceHandlerTest, RepliesPongToBroadcastPing) {
  const Error result = socket_pair_.peer_socket->Send(MakeHeartbeatMessage(
      kPlatformReceiverId, kBroadcastId, R"({"type":"PING"})"));
  ASSERT_TRUE(result.ok()) << result;

  ASSERT_EQ(1u, peer_received_messages_.size());
  const proto::CastMessage& reply = peer_received_messages_[0];
  EXPECT_EQ(kPlatformTransportId, reply.source_id());
  EXPECT_EQ(kPlatformReceiverId, reply.destination_id());
  EXPECT_EQ(kHeartbeatNamespace, reply.namespace_());
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(reply));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(json::Parse(R"({"type":"PONG"})").value(), parsed.value());
}

TEST_F(HeartbeatNamespaceHandlerTest, IgnoresNonPingPayloads) {
  ASSERT_TRUE(
      socket_pair_.peer_socket
          ->Send(MakeHeartbeatMessage(
              kPlatformTransportId, kPlatformTransportId, R"({"type":"PONG"})"))
          .ok());
  ASSERT_TRUE(socket_pair_.peer_socket
                  ->Send(MakeHeartbeatMessage(kPlatformTransportId,
                                              kPlatformTransportId, "not-json"))
                  .ok());
  ASSERT_TRUE(socket_pair_.peer_socket
                  ->Send(MakeHeartbeatMessage(kPlatformTransportId,
                                              kPlatformTransportId, "[]"))
                  .ok());
  ASSERT_TRUE(socket_pair_.peer_socket
                  ->Send(MakeHeartbeatMessage(kPlatformTransportId,
                                              kPlatformTransportId, "{}"))
                  .ok());

  EXPECT_TRUE(peer_received_messages_.empty());
}

TEST_F(HeartbeatNamespaceHandlerTest, IgnoresBinaryAndInvalidEndpointPings) {
  proto::CastMessage binary_ping;
  binary_ping.set_protocol_version(kDefaultOutgoingMessageVersion);
  binary_ping.set_source_id(kPlatformTransportId);
  binary_ping.set_destination_id(kPlatformTransportId);
  binary_ping.set_namespace_(kHeartbeatNamespace);
  binary_ping.set_payload_type(proto::CastMessage::BINARY);
  binary_ping.set_payload_binary(R"({"type":"PING"})");
  ASSERT_TRUE(socket_pair_.peer_socket->Send(binary_ping).ok());

  ASSERT_TRUE(socket_pair_.peer_socket
                  ->Send(MakeHeartbeatMessage("", kPlatformTransportId,
                                              R"({"type":"PING"})"))
                  .ok());
  ASSERT_TRUE(socket_pair_.peer_socket
                  ->Send(MakeHeartbeatMessage(
                      kBroadcastId, kPlatformTransportId, R"({"type":"PING"})"))
                  .ok());
  ASSERT_TRUE(socket_pair_.peer_socket
                  ->Send(MakeHeartbeatMessage(kPlatformTransportId, "",
                                              R"({"type":"PING"})"))
                  .ok());
  heartbeat_handler_.OnMessage(
      &router_, nullptr,
      MakeHeartbeatMessage(kPlatformReceiverId, kPlatformSenderId,
                           R"({"type":"PING"})"));

  EXPECT_TRUE(peer_received_messages_.empty());
}

TEST_F(HeartbeatNamespaceHandlerTest, IgnoresNonHeartbeatNamespace) {
  proto::CastMessage message =
      MakeSimpleUTF8Message(kReceiverNamespace, R"({"type":"PING"})");
  message.set_source_id(kPlatformReceiverId);
  message.set_destination_id(kPlatformSenderId);

  heartbeat_handler_.OnMessage(&router_, socket_, std::move(message));

  EXPECT_TRUE(peer_received_messages_.empty());
}

void ExpectPingMessage(const proto::CastMessage& message) {
  EXPECT_EQ(kPlatformTransportId, message.source_id());
  EXPECT_EQ(kPlatformTransportId, message.destination_id());
  EXPECT_EQ(kHeartbeatNamespace, message.namespace_());
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(message));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(json::Parse(R"({"type":"PING"})").value(), parsed.value());
}

class HeartbeatNamespaceHandlerKeepAliveTest : public ::testing::Test {
 protected:
  static constexpr Clock::duration kPingInterval = seconds(10);
  static constexpr Clock::duration kPongTimeout = seconds(5);

  HeartbeatNamespaceHandlerKeepAliveTest()
      : heartbeat_handler_(router_,
                           task_runner_,
                           HeartbeatNamespaceHandler::KeepAliveConfig{
                               .ping_interval = kPingInterval,
                               .pong_timeout = kPongTimeout,
                               .now_function = &FakeClock::now,
                           }) {
    socket_ = socket_pair_.socket.get();
    router_.TakeSocket(&mock_error_handler_, std::move(socket_pair_.socket));
    EXPECT_CALL(socket_pair_.mock_peer_client, OnMessage(_, _))
        .WillRepeatedly([this](CastSocket*, proto::CastMessage message) {
          peer_received_messages_.push_back(std::move(message));
        });
  }

  FakeClock clock_{Clock::time_point() + std::chrono::hours(1)};
  FakeTaskRunner task_runner_{clock_};
  ::testing::StrictMock<MockSocketErrorHandler> mock_error_handler_;
  VirtualConnectionRouter router_;
  HeartbeatNamespaceHandler heartbeat_handler_;
  FakeCastSocketPair socket_pair_;
  raw_ptr<CastSocket> socket_ = nullptr;
  std::vector<proto::CastMessage> peer_received_messages_;
};

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest, SendsPingAfterIdleInterval) {
  clock_.Advance(kPingInterval - seconds(1));
  EXPECT_TRUE(peer_received_messages_.empty());

  clock_.Advance(seconds(1));
  ASSERT_EQ(1u, peer_received_messages_.size());
  ExpectPingMessage(peer_received_messages_[0]);
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest, ResetsTimerOnPong) {
  clock_.Advance(kPingInterval);
  ASSERT_EQ(1u, peer_received_messages_.size());
  ExpectPingMessage(peer_received_messages_[0]);

  clock_.Advance(kPongTimeout - seconds(1));
  ASSERT_TRUE(
      socket_pair_.peer_socket
          ->Send(MakeHeartbeatMessage(
              kPlatformTransportId, kPlatformTransportId, R"({"type":"PONG"})"))
          .ok());

  // Advancing past the original pong deadline must not trigger a timeout.
  clock_.Advance(kPingInterval - seconds(1));
  EXPECT_EQ(1u, peer_received_messages_.size());

  // Next PING is sent `kPingInterval` after the PONG was received.
  clock_.Advance(seconds(1));
  ASSERT_EQ(2u, peer_received_messages_.size());
  ExpectPingMessage(peer_received_messages_[1]);
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest,
       ResetsTimerOnSynchronousPongReply) {
  ::testing::Mock::VerifyAndClearExpectations(&socket_pair_.mock_peer_client);
  int pings_received = 0;
  EXPECT_CALL(socket_pair_.mock_peer_client, OnMessage(_, _))
      .WillRepeatedly(
          [this, &pings_received](CastSocket*, proto::CastMessage message) {
            ExpectPingMessage(message);
            ++pings_received;
            ASSERT_TRUE(socket_pair_.peer_socket
                            ->Send(MakeHeartbeatMessage(kPlatformTransportId,
                                                        kPlatformTransportId,
                                                        R"({"type":"PONG"})"))
                            .ok());
          });

  clock_.Advance(kPingInterval);
  EXPECT_EQ(1, pings_received);

  // Even after advancing past `kPongTimeout`, no timeout fires because the
  // synchronous PONG rescheduled the idle PING timer.
  clock_.Advance(kPingInterval);
  EXPECT_EQ(2, pings_received);
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest,
       ResetsTimerOnAnyIncomingMessage) {
  proto::CastMessage receiver_msg = MakeSimpleUTF8Message(
      kReceiverNamespace, R"({"type":"GET_STATUS","requestId":1})");
  receiver_msg.set_source_id(kPlatformSenderId);
  receiver_msg.set_destination_id(kPlatformReceiverId);

  // Incoming traffic before `kPingInterval` delays the PING.
  clock_.Advance(kPingInterval - seconds(2));
  ASSERT_TRUE(socket_pair_.peer_socket->Send(receiver_msg).ok());
  clock_.Advance(seconds(5));
  EXPECT_TRUE(peer_received_messages_.empty());

  // After a full `kPingInterval` from the last message, PING is sent.
  clock_.Advance(kPingInterval - seconds(5));
  ASSERT_EQ(1u, peer_received_messages_.size());
  ExpectPingMessage(peer_received_messages_[0]);

  // Any incoming message while awaiting PONG also satisfies liveness.
  clock_.Advance(kPongTimeout - seconds(1));
  ASSERT_TRUE(socket_pair_.peer_socket->Send(receiver_msg).ok());
  clock_.Advance(kPongTimeout + seconds(1));
  EXPECT_EQ(1u, peer_received_messages_.size());
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest,
       ReportsPingTimeoutWhenPeerUnresponsive) {
  clock_.Advance(kPingInterval);
  ASSERT_EQ(1u, peer_received_messages_.size());
  ExpectPingMessage(peer_received_messages_[0]);

  // Just before pong timeout, no error should be reported.
  clock_.Advance(kPongTimeout - seconds(1));

  CastSocket* expected_socket = socket_.get();
  socket_ = nullptr;
  EXPECT_CALL(mock_error_handler_, OnError(expected_socket, _))
      .WillOnce([](CastSocket*, const Error& error) {
        EXPECT_EQ(Error::Code::kCastV2PingTimeout, error.code());
      });
  clock_.Advance(seconds(1));
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest, CloseSocketCancelsKeepAlive) {
  CastSocket* expected_socket = socket_.get();
  const int socket_id = expected_socket->socket_id();
  socket_ = nullptr;
  EXPECT_CALL(mock_error_handler_, OnClose(expected_socket));
  router_.CloseSocket(socket_id);

  clock_.Advance(kPingInterval + kPongTimeout + seconds(5));
  EXPECT_TRUE(peer_received_messages_.empty());
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest,
       ExternalSocketErrorCancelsKeepAlive) {
  CastSocket* expected_socket = socket_.get();
  socket_ = nullptr;
  EXPECT_CALL(mock_error_handler_, OnError(expected_socket, _))
      .WillOnce([](CastSocket*, const Error& error) {
        EXPECT_EQ(Error::Code::kSocketClosedFailure, error.code());
      });
  router_.OnError(expected_socket, Error::Code::kSocketClosedFailure);

  clock_.Advance(kPingInterval + kPongTimeout + seconds(5));
  EXPECT_TRUE(peer_received_messages_.empty());
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest,
       SynchronousSocketCloseDuringSendPingDoesNotCrashOrTimeout) {
  ::testing::Mock::VerifyAndClearExpectations(&socket_pair_.mock_peer_client);
  CastSocket* expected_socket = socket_.get();
  const int socket_id = expected_socket->socket_id();
  socket_ = nullptr;

  EXPECT_CALL(socket_pair_.mock_peer_client, OnMessage(_, _))
      .WillOnce([this, expected_socket, socket_id](CastSocket*,
                                                   proto::CastMessage message) {
        ExpectPingMessage(message);
        EXPECT_CALL(mock_error_handler_, OnClose(expected_socket));
        router_.CloseSocket(socket_id);
      });

  clock_.Advance(kPingInterval);
  clock_.Advance(kPongTimeout + seconds(5));
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest,
       IndependentTimersAcrossMultipleSockets) {
  FakeCastSocketPair second_pair;
  CastSocket* second_socket = second_pair.socket.get();
  std::vector<proto::CastMessage> second_peer_messages;
  EXPECT_CALL(second_pair.mock_peer_client, OnMessage(_, _))
      .WillRepeatedly(
          [&second_peer_messages](CastSocket*, proto::CastMessage message) {
            second_peer_messages.push_back(std::move(message));
          });
  router_.TakeSocket(&mock_error_handler_, std::move(second_pair.socket));

  // Advance to trigger PING on both sockets.
  clock_.Advance(kPingInterval);
  ASSERT_EQ(1u, peer_received_messages_.size());
  ASSERT_EQ(1u, second_peer_messages.size());

  // Only the first socket replies PONG.
  ASSERT_TRUE(
      socket_pair_.peer_socket
          ->Send(MakeHeartbeatMessage(
              kPlatformTransportId, kPlatformTransportId, R"({"type":"PONG"})"))
          .ok());

  // Only the second socket should time out; the first stays healthy.
  EXPECT_CALL(mock_error_handler_, OnError(second_socket, _))
      .WillOnce([](CastSocket*, const Error& error) {
        EXPECT_EQ(Error::Code::kCastV2PingTimeout, error.code());
      });
  clock_.Advance(kPongTimeout);
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest,
       PartialChunkedMessageResetsKeepAlive) {
  proto::CastMessage large_message;
  large_message.set_protocol_version(
      proto::CastMessage_ProtocolVersion_CASTV2_1_3);
  large_message.set_source_id(kPlatformSenderId);
  large_message.set_destination_id(kPlatformReceiverId);
  large_message.set_namespace_(kReceiverNamespace);
  large_message.set_payload_type(proto::CastMessage_PayloadType_STRING);
  large_message.set_payload_utf8(std::string(kMaxChunkPayloadSize + 100, 'a'));

  const ErrorOr<std::vector<proto::CastMessage>> chunks = ChunkMessage(
      large_message, proto::CastMessage_ProtocolVersion_CASTV2_1_3);
  ASSERT_TRUE(chunks.is_value());
  ASSERT_EQ(2u, chunks.value().size());

  // Deliver only the first chunk before `kPingInterval` elapses.
  clock_.Advance(kPingInterval - seconds(2));
  router_.OnMessage(socket_.get(), chunks.value()[0]);

  // Advancing past the original deadline must not send a PING because the
  // partial chunk counts as inbound socket activity.
  clock_.Advance(seconds(5));
  EXPECT_TRUE(peer_received_messages_.empty());

  // After a full `kPingInterval` from the partial chunk, PING is sent.
  clock_.Advance(kPingInterval - seconds(5));
  ASSERT_EQ(1u, peer_received_messages_.size());
  ExpectPingMessage(peer_received_messages_[0]);
}

TEST_F(HeartbeatNamespaceHandlerKeepAliveTest,
       SendPingFailureStillTriggersPongTimeout) {
  auto mock_connection =
      std::make_unique<::testing::NiceMock<MockTlsConnection>>(
          IPEndpoint{{10, 0, 1, 7}, 1234}, IPEndpoint{{10, 0, 1, 9}, 4321});
  MockTlsConnection* raw_connection = mock_connection.get();
  EXPECT_CALL(*raw_connection, Send(_)).WillOnce(Return(false));

  MockCastSocketClient dummy_client;
  auto stalled_socket =
      std::make_unique<CastSocket>(std::move(mock_connection), &dummy_client);
  CastSocket* stalled_socket_ptr = stalled_socket.get();
  router_.TakeSocket(&mock_error_handler_, std::move(stalled_socket));

  // First socket also pings and replies PONG so only the stalled socket times
  // out.
  clock_.Advance(kPingInterval);
  ASSERT_EQ(1u, peer_received_messages_.size());
  ASSERT_TRUE(
      socket_pair_.peer_socket
          ->Send(MakeHeartbeatMessage(
              kPlatformTransportId, kPlatformTransportId, R"({"type":"PONG"})"))
          .ok());

  EXPECT_CALL(mock_error_handler_, OnError(stalled_socket_ptr, _))
      .WillOnce([](CastSocket*, const Error& error) {
        EXPECT_EQ(Error::Code::kCastV2PingTimeout, error.code());
      });
  clock_.Advance(kPongTimeout);
}

TEST(HeartbeatNamespaceHandlerConfigTest, PongTimeoutGreaterThanPingInterval) {
  constexpr Clock::duration kShortPingInterval = seconds(5);
  constexpr Clock::duration kLongPongTimeout = seconds(12);

  FakeClock clock{Clock::time_point() + std::chrono::hours(1)};
  FakeTaskRunner task_runner{clock};
  ::testing::StrictMock<MockSocketErrorHandler> error_handler;
  VirtualConnectionRouter router;
  HeartbeatNamespaceHandler handler(router, task_runner,
                                    HeartbeatNamespaceHandler::KeepAliveConfig{
                                        .ping_interval = kShortPingInterval,
                                        .pong_timeout = kLongPongTimeout,
                                        .now_function = &FakeClock::now,
                                    });
  FakeCastSocketPair socket_pair;
  CastSocket* socket_ptr = socket_pair.socket.get();
  std::vector<proto::CastMessage> peer_messages;
  EXPECT_CALL(socket_pair.mock_peer_client, OnMessage(_, _))
      .WillRepeatedly([&peer_messages](CastSocket*, proto::CastMessage msg) {
        peer_messages.push_back(std::move(msg));
      });
  router.TakeSocket(&error_handler, std::move(socket_pair.socket));

  // PING is sent after 5s.
  clock.Advance(kShortPingInterval);
  ASSERT_EQ(1u, peer_messages.size());
  ExpectPingMessage(peer_messages[0]);

  // Receive PONG at 6s into the 12s pong timeout; the rescheduled PING (at +5s)
  // is earlier than the previous pong deadline (+6s remaining) and must
  // supersede it.
  clock.Advance(seconds(6));
  ASSERT_TRUE(
      socket_pair.peer_socket
          ->Send(MakeHeartbeatMessage(
              kPlatformTransportId, kPlatformTransportId, R"({"type":"PONG"})"))
          .ok());

  clock.Advance(kShortPingInterval - seconds(1));
  EXPECT_EQ(1u, peer_messages.size());

  clock.Advance(seconds(1));
  ASSERT_EQ(2u, peer_messages.size());
  ExpectPingMessage(peer_messages[1]);

  // Without another PONG, timeout fires after the full 12s pong timeout.
  clock.Advance(kLongPongTimeout - seconds(1));
  EXPECT_CALL(error_handler, OnError(socket_ptr, _))
      .WillOnce([](CastSocket*, const Error& error) {
        EXPECT_EQ(Error::Code::kCastV2PingTimeout, error.code());
      });
  clock.Advance(seconds(1));
}

TEST(HeartbeatNamespaceHandlerConfigTest, InvalidKeepAliveConfigChecks) {
  FakeClock clock{Clock::time_point() + std::chrono::hours(1)};
  FakeTaskRunner task_runner{clock};
  VirtualConnectionRouter router;

  EXPECT_DEATH_IF_SUPPORTED(
      HeartbeatNamespaceHandler(router, task_runner,
                                HeartbeatNamespaceHandler::KeepAliveConfig{
                                    .ping_interval = Clock::duration::zero(),
                                    .pong_timeout = seconds(5),
                                    .now_function = &FakeClock::now,
                                }),
      "");
  EXPECT_DEATH_IF_SUPPORTED(
      HeartbeatNamespaceHandler(router, task_runner,
                                HeartbeatNamespaceHandler::KeepAliveConfig{
                                    .ping_interval = seconds(5),
                                    .pong_timeout = Clock::duration::zero(),
                                    .now_function = &FakeClock::now,
                                }),
      "");
  EXPECT_DEATH_IF_SUPPORTED(
      HeartbeatNamespaceHandler(router, task_runner,
                                HeartbeatNamespaceHandler::KeepAliveConfig{
                                    .ping_interval = seconds(5),
                                    .pong_timeout = seconds(5),
                                    .now_function = nullptr,
                                }),
      "");
}

TEST(HeartbeatNamespaceHandlerConfigTest,
     PassiveModeWithTaskRunnerDoesNotSendPing) {
  FakeClock clock{Clock::time_point() + std::chrono::hours(1)};
  FakeTaskRunner task_runner{clock};
  ::testing::StrictMock<MockSocketErrorHandler> error_handler;
  VirtualConnectionRouter router;
  HeartbeatNamespaceHandler handler(router, task_runner, std::nullopt);
  FakeCastSocketPair socket_pair;
  EXPECT_CALL(socket_pair.mock_peer_client, OnMessage(_, _)).Times(0);
  router.TakeSocket(&error_handler, std::move(socket_pair.socket));

  clock.Advance(HeartbeatNamespaceHandler::kDefaultPingInterval +
                HeartbeatNamespaceHandler::kDefaultPongTimeout + seconds(10));
}

TEST(HeartbeatNamespaceHandlerConfigTest,
     MonitorsSocketsTakenBeforeHandlerConstruction) {
  FakeClock clock{Clock::time_point() + std::chrono::hours(1)};
  FakeTaskRunner task_runner{clock};
  ::testing::StrictMock<MockSocketErrorHandler> error_handler;
  VirtualConnectionRouter router;
  FakeCastSocketPair socket_pair;
  CastSocket* socket_ptr = socket_pair.socket.get();
  std::vector<proto::CastMessage> peer_messages;
  EXPECT_CALL(socket_pair.mock_peer_client, OnMessage(_, _))
      .WillRepeatedly([&peer_messages](CastSocket*, proto::CastMessage msg) {
        peer_messages.push_back(std::move(msg));
      });
  router.TakeSocket(&error_handler, std::move(socket_pair.socket));

  HeartbeatNamespaceHandler handler(router, task_runner,
                                    HeartbeatNamespaceHandler::KeepAliveConfig{
                                        .ping_interval = seconds(5),
                                        .pong_timeout = seconds(3),
                                        .now_function = &FakeClock::now,
                                    });

  clock.Advance(seconds(5));
  ASSERT_EQ(1u, peer_messages.size());
  ExpectPingMessage(peer_messages[0]);

  EXPECT_CALL(error_handler, OnError(socket_ptr, _))
      .WillOnce([](CastSocket*, const Error& error) {
        EXPECT_EQ(Error::Code::kCastV2PingTimeout, error.code());
      });
  clock.Advance(seconds(3));
}

TEST(HeartbeatNamespaceHandlerConfigTest, DestroyHandlerCancelsArmedAlarms) {
  FakeClock clock{Clock::time_point() + std::chrono::hours(1)};
  FakeTaskRunner task_runner{clock};
  ::testing::StrictMock<MockSocketErrorHandler> error_handler;
  VirtualConnectionRouter router;
  FakeCastSocketPair socket_pair;
  EXPECT_CALL(socket_pair.mock_peer_client, OnMessage(_, _)).Times(0);
  EXPECT_CALL(error_handler, OnError(_, _)).Times(0);
  router.TakeSocket(&error_handler, std::move(socket_pair.socket));

  std::optional<HeartbeatNamespaceHandler> handler;
  handler.emplace(router, task_runner,
                  HeartbeatNamespaceHandler::KeepAliveConfig{
                      .ping_interval = seconds(5),
                      .pong_timeout = seconds(3),
                      .now_function = &FakeClock::now,
                  });

  // Destroy while SendPing alarm is armed; advancing past interval + timeout
  // must not send a PING or report an error.
  handler.reset();
  clock.Advance(seconds(10));

  // Re-arm and advance to send PING, then destroy while OnPongTimeout alarm is
  // armed.
  ::testing::Mock::VerifyAndClearExpectations(&socket_pair.mock_peer_client);
  std::vector<proto::CastMessage> peer_messages;
  EXPECT_CALL(socket_pair.mock_peer_client, OnMessage(_, _))
      .WillOnce([&peer_messages](CastSocket*, proto::CastMessage msg) {
        peer_messages.push_back(std::move(msg));
      });
  handler.emplace(router, task_runner,
                  HeartbeatNamespaceHandler::KeepAliveConfig{
                      .ping_interval = seconds(5),
                      .pong_timeout = seconds(3),
                      .now_function = &FakeClock::now,
                  });
  clock.Advance(seconds(5));
  ASSERT_EQ(1u, peer_messages.size());
  ExpectPingMessage(peer_messages[0]);

  handler.reset();
  clock.Advance(seconds(5));
}

}  // namespace
}  // namespace openscreen::cast
