// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/streaming/public/environment.h"

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

#include "cast/streaming/impl/rtp_defines.h"
#include "platform/api/task_runner.h"
#include "platform/base/byte_span.h"
#include "util/osp_logging.h"

namespace openscreen::cast {

Environment::PacketConsumer::~PacketConsumer() = default;

Environment::SocketSubscriber::~SocketSubscriber() = default;

Environment::Environment(ClockNowFunctionPtr now_function,
                         TaskRunner& task_runner,
                         const IPEndpoint& local_endpoint)
    : now_function_(now_function),
      task_runner_(task_runner),
      local_endpoint_(local_endpoint) {
  OSP_CHECK(now_function_);
  ErrorOr<std::unique_ptr<UdpSocket>> result =
      UdpSocket::Create(*task_runner_, this, local_endpoint);
  if (result.is_error()) {
    OSP_LOG_ERROR << "Unable to create a UDP socket bound to " << local_endpoint
                  << ": " << result.error();
    return;
  }
  const_cast<std::unique_ptr<UdpSocket>&>(socket_) = std::move(result.value());
  OSP_CHECK(socket_);
  // Only fixed-port sockets (e.g., a receiver bound to its well-known port)
  // allow address reuse, to keep their existing binding behavior. Sockets bound
  // to an ephemeral port must not: otherwise, the OS may hand out a port that
  // is already held by another reusable socket (e.g., a concurrent Environment
  // for another receiver), and then deliver that port's unicast traffic (such
  // as RTCP) to only one of them.
  socket_->SetReuseAddress(local_endpoint.port != 0);
  socket_->Bind();
}

Environment::~Environment() = default;

IPEndpoint Environment::GetBoundLocalEndpoint() const {
  if (socket_) {
    return socket_->GetLocalEndpoint();
  }
  return IPEndpoint{};
}

void Environment::SetSocketStateForTesting(SocketState state) {
  state_ = state;
  if (socket_subscriber_) {
    switch (state_) {
      case SocketState::kReady:
        socket_subscriber_->OnSocketReady();
        break;
      case SocketState::kInvalid:
        socket_subscriber_->OnSocketInvalid(Error::Code::kSocketFailure);
        break;
      default:
        break;
    }
  }
}

void Environment::SetSocketSubscriber(SocketSubscriber* subscriber) {
  socket_subscriber_ = subscriber;
}

void Environment::SetStatisticsCollector(StatisticsCollector* collector) {
  statistics_collector_ = collector;
}

void Environment::ConsumeIncomingPackets(PacketConsumer* packet_consumer) {
  OSP_CHECK(packet_consumer);
  OSP_CHECK(!packet_consumer_);
  packet_consumer_ = packet_consumer;
}

void Environment::DropIncomingPackets() {
  packet_consumer_ = nullptr;
}

int Environment::GetMaxPacketSize() const {
  // Use the standard 1500-byte Ethernet MTU minus IP/UDP headers. Although
  // 802.11 supports larger MAC frames, OS Wi-Fi stacks default to a 1500-byte
  // IP MTU for Ethernet bridging and legacy Cast receivers cap receive buffers
  // at 1500 bytes (so probing higher requires receiver opt-in). Sub-1500 paths
  // (e.g., VPNs/tunnels) would instead benefit from downward path MTU
  // discovery. See discussion in rtp_defines.h.
  const IPAddress::Version version = remote_endpoint_.address
                                         ? remote_endpoint_.address.version()
                                         : local_endpoint_.address.version();
  switch (version) {
    case IPAddress::Version::kV4:
      return kMaxRtpPacketSizeForIpv4UdpOnEthernet;
    case IPAddress::Version::kV6:
      return kMaxRtpPacketSizeForIpv6UdpOnEthernet;
    default:
      OSP_NOTREACHED();
  }
}

void Environment::SetDscp(UdpSocket::DscpMode mode) {
  if (socket_) {
    socket_->SetDscp(mode);
  }
}

void Environment::SetReceiveBufferSize(size_t size) {
  if (socket_) {
    socket_->SetReceiveBufferSize(size);
  }
}

void Environment::SetSendBufferSize(size_t size) {
  if (socket_) {
    socket_->SetSendBufferSize(size);
  }
}

void Environment::SendPacket(ByteView packet, PacketMetadata metadata) {
  OSP_CHECK(remote_endpoint_.address);
  OSP_CHECK_NE(remote_endpoint_.port, 0);
  if (socket_) {
    socket_->SendMessage(packet, remote_endpoint_);
  }
  if (statistics_collector_) {
    statistics_collector_->CollectPacketSentEvent(packet, metadata);
  }
}

void Environment::SendPackets(std::span<const PacketWithMetadata> packets) {
  if (packets.empty()) {
    return;
  }
  OSP_CHECK(remote_endpoint_.address);
  OSP_CHECK_NE(remote_endpoint_.port, 0);
  if (socket_) {
    constexpr size_t kInlineCapacity = 64;
    if (packets.size() <= kInlineCapacity) {
      std::array<ByteView, kInlineCapacity> views;
      for (size_t i = 0; i < packets.size(); ++i) {
        views[i] = packets[i].content;
      }
      socket_->SendMessages(
          std::span<const ByteView>(views).first(packets.size()),
          remote_endpoint_);
    } else {
      std::vector<ByteView> views;
      views.reserve(packets.size());
      for (const PacketWithMetadata& packet : packets) {
        views.push_back(packet.content);
      }
      socket_->SendMessages(views, remote_endpoint_);
    }
  }
  if (statistics_collector_) {
    for (const PacketWithMetadata& packet : packets) {
      statistics_collector_->CollectPacketSentEvent(packet.content,
                                                    packet.metadata);
    }
  }
}

void Environment::OnBound(UdpSocket* socket) {
  OSP_CHECK_EQ(socket, socket_.get());
  state_ = SocketState::kReady;

  if (socket_subscriber_) {
    socket_subscriber_->OnSocketReady();
  }
}

void Environment::OnError(UdpSocket* socket, const Error& error) {
  OSP_CHECK_EQ(socket, socket_.get());
  // Usually OnError() is only called for non-recoverable Errors. However,
  // OnSendError() and OnRead() delegate to this method, to handle their hard
  // error cases as well. So, return early here if `error` is recoverable.
  if (error.ok() || error.code() == Error::Code::kAgain) {
    return;
  }

  state_ = SocketState::kInvalid;
  if (socket_subscriber_) {
    socket_subscriber_->OnSocketInvalid(error);
  } else {
    // Default behavior when there are no subscribers.
    OSP_LOG_ERROR << "For UDP socket bound to " << socket_->GetLocalEndpoint()
                  << ": " << error;
  }
}

void Environment::OnSendError(UdpSocket* socket, const Error& error) {
  OnError(socket, error);
}

void Environment::OnRead(UdpSocket* socket,
                         ErrorOr<UdpPacket> packet_or_error) {
  if (!packet_consumer_) {
    return;
  }

  if (packet_or_error.is_error()) {
    OnError(socket, packet_or_error.error());
    return;
  }

  // Ideally, the arrival time would come from the operating system's network
  // stack (e.g., by using the SO_TIMESTAMP sockopt on POSIX systems). However,
  // there would still be the problem of mapping the timestamp to a value in
  // terms of Clock::time_point. So, just sample the Clock here and call that
  // the "arrival time." While this can add variance within the system, it
  // should be minimal, assuming not too much time has elapsed between the
  // actual packet receive event and the when this code here is executing.
  const Clock::time_point arrival_time = now_function_();

  UdpPacket packet = std::move(packet_or_error.value());
  packet_consumer_->OnReceivedPacket(
      packet.source(), arrival_time,
      std::move(static_cast<std::vector<uint8_t>&>(packet)));
}

}  // namespace openscreen::cast
