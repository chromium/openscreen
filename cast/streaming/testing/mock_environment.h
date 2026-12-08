// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_STREAMING_TESTING_MOCK_ENVIRONMENT_H_
#define CAST_STREAMING_TESTING_MOCK_ENVIRONMENT_H_

#include <span>

#include "cast/streaming/public/environment.h"
#include "gmock/gmock.h"

namespace openscreen::cast {

// An Environment that can intercept all packet sends, for unit testing.
class MockEnvironment : public Environment {
 public:
  MockEnvironment(ClockNowFunctionPtr now_function,
                  TaskRunner& task_runner,
                  const IPEndpoint& local_endpoint = IPEndpoint::kAnyV4());
  ~MockEnvironment() override;

  // Used to return fake values, to simulate a bound socket for testing.
  MOCK_METHOD(IPEndpoint, GetBoundLocalEndpoint, (), (const, override));

  // Used for intercepting packet sends from the implementation under test.
  MOCK_METHOD(void,
              SendPacket,
              (ByteView packet, PacketMetadata metadata),
              (override));

  void SendPackets(std::span<const PacketWithMetadata> packets) override {
    for (const PacketWithMetadata& packet : packets) {
      SendPacket(packet.content, packet.metadata);
    }
  }

  // Used for intercepting socket buffer size configuration from the
  // implementation under test.
  MOCK_METHOD(void, SetReceiveBufferSize, (size_t), (override));
  MOCK_METHOD(void, SetSendBufferSize, (size_t), (override));

  // Used for intercepting DSCP configuration from the implementation under
  // test.
  MOCK_METHOD(void, SetDscp, (UdpSocket::DscpMode), (override));
};

}  // namespace openscreen::cast

#endif  // CAST_STREAMING_TESTING_MOCK_ENVIRONMENT_H_
