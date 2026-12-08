// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/standalone_sender/testing/packet_drop_environment.h"

#include <vector>

namespace openscreen::cast {

PacketDropEnvironment::PacketDropEnvironment(ClockNowFunctionPtr now_function,
                                             TaskRunner& task_runner,
                                             const IPEndpoint& local_endpoint,
                                             PacketDropConfig drop_config)
    : Environment(now_function, task_runner, local_endpoint),
      dropper_(drop_config) {}

PacketDropEnvironment::~PacketDropEnvironment() = default;

void PacketDropEnvironment::SendPacket(ByteView packet,
                                       PacketMetadata metadata) {
  if (!dropper_.ShouldDrop(packet, metadata.stream_type, now())) {
    Environment::SendPacket(packet, metadata);
  }
}

void PacketDropEnvironment::SendPackets(
    std::span<const PacketWithMetadata> packets) {
  std::vector<PacketWithMetadata> kept_packets;
  kept_packets.reserve(packets.size());
  const Clock::time_point send_time = now();
  for (const PacketWithMetadata& packet : packets) {
    if (!dropper_.ShouldDrop(packet.content, packet.metadata.stream_type,
                             send_time)) {
      kept_packets.push_back(packet);
    }
  }
  if (!kept_packets.empty()) {
    Environment::SendPackets(kept_packets);
  }
}

}  // namespace openscreen::cast
