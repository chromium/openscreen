// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/public/cast_socket.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cast/common/channel/message_framer.h"
#include "cast/common/channel/proto/cast_channel.pb.h"
#include "cast/common/channel/testing/fake_cast_socket.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/test/mock_tls_connection.h"

namespace openscreen::cast {

using proto::CastMessage;

namespace {

using ::testing::_;
using ::testing::Return;

class CastSocketTest : public ::testing::Test {
 public:
  void SetUp() override {
    message_.set_protocol_version(CastMessage::CASTV2_1_0);
    message_.set_source_id("source");
    message_.set_destination_id("destination");
    message_.set_namespace_("namespace");
    message_.set_payload_type(CastMessage::STRING);
    message_.set_payload_utf8("payload");
    ErrorOr<std::vector<uint8_t>> serialized_or_error =
        message_serialization::Serialize(message_);
    ASSERT_TRUE(serialized_or_error);
    frame_serial_ = std::move(serialized_or_error.value());
  }

 protected:
  MockTlsConnection& connection() { return *fake_socket_.connection; }
  MockCastSocketClient& mock_client() { return fake_socket_.mock_client; }
  CastSocket& socket() { return fake_socket_.socket; }

  FakeCastSocket fake_socket_;
  CastMessage message_;
  std::vector<uint8_t> frame_serial_;
};

}  // namespace

TEST_F(CastSocketTest, SendMessage) {
  EXPECT_CALL(connection(), Send(_)).WillOnce([this](ByteView data) {
    EXPECT_EQ(frame_serial_, std::vector<uint8_t>(data.begin(), data.end()));
    return true;
  });
  ASSERT_TRUE(socket().Send(message_).ok());
}

TEST_F(CastSocketTest, SendMessageQueuesWhenWriteBlockedAndDrainsInFifoOrder) {
  CastMessage second_message = message_;
  second_message.set_payload_utf8("second-payload");
  ErrorOr<std::vector<uint8_t>> second_serial =
      message_serialization::Serialize(second_message);
  ASSERT_TRUE(second_serial);

  // First three messages send immediately.
  EXPECT_CALL(connection(), Send(_))
      .Times(3)
      .WillRepeatedly([this](ByteView data) {
        EXPECT_EQ(frame_serial_,
                  std::vector<uint8_t>(data.begin(), data.end()));
        return true;
      })
      .RetiresOnSaturation();
  ASSERT_TRUE(socket().Send(message_).ok());
  ASSERT_TRUE(socket().Send(message_).ok());
  ASSERT_TRUE(socket().Send(message_).ok());

  // Next send blocks and gets queued; a subsequent message is queued behind it
  // without attempting to bypass FIFO order on the connection.
  EXPECT_CALL(connection(), Send(_))
      .WillOnce(Return(false))
      .RetiresOnSaturation();
  ASSERT_TRUE(socket().Send(message_).ok());
  ASSERT_TRUE(socket().Send(second_message).ok());

  // First OnWriteReady() drains the first queued frame, then blocks on the
  // second.
  {
    ::testing::InSequence seq;
    EXPECT_CALL(connection(), Send(_)).WillOnce([this](ByteView data) {
      EXPECT_EQ(frame_serial_, std::vector<uint8_t>(data.begin(), data.end()));
      return true;
    });
    EXPECT_CALL(connection(), Send(_))
        .WillOnce([&second_serial](ByteView data) {
          EXPECT_EQ(second_serial.value(),
                    std::vector<uint8_t>(data.begin(), data.end()));
          return false;
        });
  }
  connection().OnWriteReady();

  // Second OnWriteReady() drains the remaining frame.
  EXPECT_CALL(connection(), Send(_)).WillOnce([&second_serial](ByteView data) {
    EXPECT_EQ(second_serial.value(),
              std::vector<uint8_t>(data.begin(), data.end()));
    return true;
  });
  connection().OnWriteReady();
}

TEST_F(CastSocketTest, SendMessageReturnsAgainWhenWriteQueueFull) {
  CastMessage large_message = message_;
  large_message.set_payload_utf8(std::string(60000, 'a'));
  ErrorOr<std::vector<uint8_t>> large_serial =
      message_serialization::Serialize(large_message);
  ASSERT_TRUE(large_serial);
  const size_t frame_size = large_serial.value().size();
  const size_t max_frames = CastSocket::kMaxQueuedWriteBytes / frame_size;
  ASSERT_GT(max_frames, 1u);

  // First Send() blocks and queues; subsequent Send() calls queue until the
  // byte cap is reached without re-invoking connection().Send().
  EXPECT_CALL(connection(), Send(_))
      .WillOnce(Return(false))
      .RetiresOnSaturation();
  for (size_t i = 0; i < max_frames; ++i) {
    ASSERT_TRUE(socket().Send(large_message).ok()) << "frame " << i;
  }

  // Exceeding kMaxQueuedWriteBytes returns kAgain without dropping queued data.
  EXPECT_EQ(socket().Send(large_message).code(), Error::Code::kAgain);

  // Draining frees capacity so subsequent sends can queue up to
  // kMaxQueuedWriteBytes again.
  EXPECT_CALL(connection(), Send(_))
      .Times(max_frames)
      .WillRepeatedly(Return(true))
      .RetiresOnSaturation();
  connection().OnWriteReady();

  EXPECT_CALL(connection(), Send(_))
      .WillOnce(Return(false))
      .RetiresOnSaturation();
  for (size_t i = 0; i < max_frames; ++i) {
    ASSERT_TRUE(socket().Send(large_message).ok()) << "re-queued frame " << i;
  }
  EXPECT_EQ(socket().Send(large_message).code(), Error::Code::kAgain);
}

TEST_F(CastSocketTest, SendMessageClearsWriteQueueOnError) {
  EXPECT_CALL(connection(), Send(_))
      .WillOnce(Return(false))
      .RetiresOnSaturation();
  ASSERT_TRUE(socket().Send(message_).ok());

  EXPECT_CALL(mock_client(), OnError(&socket(), _)).Times(1);
  connection().OnError(Error::Code::kSocketClosedFailure);

  // OnWriteReady() after a terminal error must not transmit dropped frames.
  EXPECT_CALL(connection(), Send(_)).Times(0);
  connection().OnWriteReady();
  EXPECT_EQ(socket().Send(message_).code(), Error::Code::kSocketClosedFailure);
}

TEST_F(CastSocketTest, SendMessageDoesNotQueueAfterSynchronousFatalError) {
  EXPECT_CALL(mock_client(), OnError(&socket(), _)).Times(1);
  EXPECT_CALL(connection(), Send(_)).WillOnce([this](ByteView) {
    connection().OnError(Error::Code::kSocketSendFailure);
    return false;
  });

  EXPECT_EQ(socket().Send(message_).code(), Error::Code::kSocketClosedFailure);

  EXPECT_CALL(connection(), Send(_)).Times(0);
  connection().OnWriteReady();
}

TEST_F(CastSocketTest, SendMessageReportsSerializationErrorWhileWriteBlocked) {
  EXPECT_CALL(connection(), Send(_))
      .WillOnce(Return(false))
      .RetiresOnSaturation();
  ASSERT_TRUE(socket().Send(message_).ok());

  // Oversized payload fails serialization immediately even while write-blocked.
  CastMessage invalid_message = message_;
  invalid_message.set_payload_utf8(std::string(70000, 'z'));
  EXPECT_FALSE(socket().Send(invalid_message).ok());
}

TEST_F(CastSocketTest, ReadCompleteMessage) {
  const uint8_t* data = frame_serial_.data();
  EXPECT_CALL(mock_client(), OnMessage(_, _))
      .WillOnce([this](CastSocket* socket, CastMessage message) {
        EXPECT_EQ(message_.SerializeAsString(), message.SerializeAsString());
      });
  connection().OnRead(std::vector<uint8_t>(data, data + frame_serial_.size()));
}

TEST_F(CastSocketTest, ReadChunkedMessage) {
  const uint8_t* data = frame_serial_.data();
  EXPECT_CALL(mock_client(), OnError(_, _)).Times(0);
  EXPECT_CALL(mock_client(), OnMessage(_, _)).Times(0);
  connection().OnRead(std::vector<uint8_t>(data, data + 10));

  EXPECT_CALL(mock_client(), OnMessage(_, _))
      .WillOnce([this](CastSocket* socket, CastMessage message) {
        EXPECT_EQ(message_.SerializeAsString(), message.SerializeAsString());
      });
  connection().OnRead(
      std::vector<uint8_t>(data + 10, data + frame_serial_.size()));

  std::vector<uint8_t> double_message;
  double_message.insert(double_message.end(), frame_serial_.begin(),
                        frame_serial_.end());
  double_message.insert(double_message.end(), frame_serial_.begin(),
                        frame_serial_.end());
  data = double_message.data();
  EXPECT_CALL(mock_client(), OnMessage(_, _))
      .WillOnce([this](CastSocket* socket, CastMessage message) {
        EXPECT_EQ(message_.SerializeAsString(), message.SerializeAsString());
      });
  connection().OnRead(
      std::vector<uint8_t>(data, data + frame_serial_.size() + 10));

  EXPECT_CALL(mock_client(), OnMessage(_, _))
      .WillOnce([this](CastSocket* socket, CastMessage message) {
        EXPECT_EQ(message_.SerializeAsString(), message.SerializeAsString());
      });
  connection().OnRead(std::vector<uint8_t>(data + frame_serial_.size() + 10,
                                           data + double_message.size()));
}

TEST_F(CastSocketTest, ReadMultipleMessagesPerBlock) {
  CastMessage message2;
  std::vector<uint8_t> frame_serial2;
  message2.set_protocol_version(CastMessage::CASTV2_1_0);
  message2.set_source_id("alt-source");
  message2.set_destination_id("alt-destination");
  message2.set_namespace_("alt-namespace");

  // Some devices will populate the binary field with string data.
  message2.set_payload_type(CastMessage::STRING);
  message2.set_payload_binary("alternate payload");
  ErrorOr<std::vector<uint8_t>> serialized_or_error =
      message_serialization::Serialize(message2);
  ASSERT_TRUE(serialized_or_error);
  frame_serial2 = std::move(serialized_or_error.value());

  std::vector<uint8_t> send_data;
  send_data.reserve(frame_serial_.size() + frame_serial2.size());
  send_data.insert(send_data.end(), frame_serial_.begin(), frame_serial_.end());
  send_data.insert(send_data.end(), frame_serial2.begin(), frame_serial2.end());
  EXPECT_CALL(mock_client(), OnMessage(_, _))
      .WillOnce([this](CastSocket* socket, CastMessage message) {
        EXPECT_EQ(message_.SerializeAsString(), message.SerializeAsString());
      })
      .WillOnce([message2](CastSocket* socket, CastMessage message) {
        EXPECT_EQ(message2.SerializeAsString(), message.SerializeAsString());
      });
  connection().OnRead(std::move(send_data));
}

// Tests that the socket stops processing buffered messages, without touching
// any of its state, if the client destroys the socket from within its
// OnMessage() callback.
TEST_F(CastSocketTest, StopsReadingIfDestroyedDuringOnMessage) {
  MockCastSocketClient client;
  auto owned_connection = std::make_unique<MockTlsConnection>(
      IPEndpoint{{10, 0, 1, 7}, 1234}, IPEndpoint{{10, 0, 1, 9}, 4321});
  MockTlsConnection* const connection = owned_connection.get();
  auto socket =
      std::make_unique<CastSocket>(std::move(owned_connection), &client);

  // Two complete messages arrive in the same block. The client destroys the
  // socket after the first one, so the second must never be delivered.
  std::vector<uint8_t> two_messages = frame_serial_;
  two_messages.insert(two_messages.end(), frame_serial_.begin(),
                      frame_serial_.end());
  EXPECT_CALL(client, OnMessage(_, _))
      .WillOnce([&socket](CastSocket*, CastMessage) { socket.reset(); });
  connection->OnRead(std::move(two_messages));
  EXPECT_FALSE(socket);
}

TEST_F(CastSocketTest, ReportsFatalErrorOnInvalidMessageHeader) {
  EXPECT_CALL(mock_client(), OnMessage(_, _)).Times(0);
  EXPECT_CALL(mock_client(), OnError(&socket(), _))
      .WillOnce([](CastSocket*, const Error& error) {
        EXPECT_EQ(error.code(), Error::Code::kCastV2InvalidMessage);
      });

  // Zero-length body header is invalid.
  connection().OnRead({0, 0, 0, 0});

  // Socket is now in error state; further sends fail and further reads are
  // ignored without firing OnError or OnMessage again.
  EXPECT_EQ(socket().Send(message_).code(), Error::Code::kSocketClosedFailure);
  connection().OnRead(frame_serial_);
}

TEST_F(CastSocketTest, ReportsFatalErrorOnCorruptProtobufBody) {
  std::vector<uint8_t> corrupt = frame_serial_;
  std::fill(corrupt.begin() + 4, corrupt.end(), 'x');

  EXPECT_CALL(mock_client(), OnMessage(_, _)).Times(0);
  EXPECT_CALL(mock_client(), OnError(&socket(), _))
      .WillOnce([](CastSocket*, const Error& error) {
        EXPECT_EQ(error.code(), Error::Code::kCastV2InvalidMessage);
      });

  connection().OnRead(std::move(corrupt));
  EXPECT_EQ(socket().Send(message_).code(), Error::Code::kSocketClosedFailure);
}

TEST_F(CastSocketTest, SanitizedAddress) {
  std::array<uint8_t, 2> result1 = socket().GetSanitizedIpAddress();
  EXPECT_EQ(result1[0], 1u);
  EXPECT_EQ(result1[1], 9u);

  FakeCastSocket v6_socket(IPEndpoint{{1, 2, 3, 4}, 1025},
                           IPEndpoint{{0x1819, 0x1a1b, 0x1c1d, 0x1e1f, 0x207b,
                                       0x7c7d, 0x7e7f, 0x8081},
                                      4321});
  std::array<uint8_t, 2> result2 = v6_socket.socket.GetSanitizedIpAddress();
  EXPECT_EQ(result2[0], 128);
  EXPECT_EQ(result2[1], 129);
}

}  // namespace openscreen::cast
