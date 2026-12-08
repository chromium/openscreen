// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "platform/api/udp_socket.h"

#include <array>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/base/byte_span.h"
#include "platform/base/ip_address.h"
#include "platform/test/mock_udp_socket.h"

namespace openscreen {
namespace {

using testing::_;
using testing::ElementsAreArray;
using testing::InSequence;

TEST(UdpSocketTest, DefaultSendMessagesEmptyIsNoOp) {
  testing::StrictMock<MockUdpSocket> socket;
  const IPEndpoint dest{IPAddress::kV4LoopbackAddress(), 12345};

  EXPECT_CALL(socket, SendMessage(_, _)).Times(0);
  socket.SendMessages({}, dest);
}

TEST(UdpSocketTest, DefaultSendMessagesForwardsInOrderToSendMessage) {
  testing::StrictMock<MockUdpSocket> socket;
  const IPEndpoint dest{IPAddress::kV4LoopbackAddress(), 12345};

  const std::string p0 = "first";
  const std::string p1 = "second-packet";
  const std::string p2 = "third";
  const std::array<ByteView, 3> messages = {
      ByteViewFromString(p0), ByteViewFromString(p1), ByteViewFromString(p2)};

  {
    InSequence seq;
    EXPECT_CALL(socket,
                SendMessage(ElementsAreArray(ByteViewFromString(p0)), dest));
    EXPECT_CALL(socket,
                SendMessage(ElementsAreArray(ByteViewFromString(p1)), dest));
    EXPECT_CALL(socket,
                SendMessage(ElementsAreArray(ByteViewFromString(p2)), dest));
  }
  socket.SendMessages(messages, dest);
}

}  // namespace
}  // namespace openscreen
