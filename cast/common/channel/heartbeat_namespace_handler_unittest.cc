// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/channel/heartbeat_namespace_handler.h"

#include <string>
#include <utility>
#include <vector>

#include "cast/common/channel/message_util.h"
#include "cast/common/channel/proto/cast_channel.pb.h"
#include "cast/common/channel/testing/fake_cast_socket.h"
#include "cast/common/channel/testing/mock_socket_error_handler.h"
#include "cast/common/channel/virtual_connection_router.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "util/json/json_serialization.h"
#include "util/json/json_value.h"
#include "util/raw_ptr.h"

namespace openscreen::cast {
namespace {

using ::testing::_;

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

}  // namespace
}  // namespace openscreen::cast
