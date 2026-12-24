// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "platform/impl/udp_socket_reader.h"

#include <chrono>
#include <functional>

#include "platform/impl/udp_socket_posix.h"
#include "util/osp_logging.h"
#include "util/std_util.h"

namespace openscreen {

UdpSocketReader::UdpSocketReader(SocketHandleWaiter& waiter)
    : waiter_(waiter) {}

UdpSocketReader::~UdpSocketReader() {
  waiter_->UnsubscribeAll(this);
}

void UdpSocketReader::ProcessReadyHandle(SocketHandleRef handle,
                                         uint32_t flags) {
  OSP_CHECK(flags & SocketHandleWaiter::Flags::kReadable);
  std::lock_guard<std::mutex> lock(mutex_);
  // NOTE: Because sockets_ is expected to remain small, the performance here
  // is better than using an unordered_set.
  for (UdpSocketImpl* socket : sockets_) {
    if (socket->GetHandle() == handle) {
      socket->ReceiveMessage();
      break;
    }
  }
}

bool UdpSocketReader::HasPendingWrite(SocketHandleRef handle) {
  OSP_NOTREACHED();
}

void UdpSocketReader::OnCreate(UdpSocket* socket) {
  UdpSocketImpl* read_socket = static_cast<UdpSocketImpl*>(socket);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sockets_.push_back(read_socket);
  }
  // We only care about read events.
  waiter_->Subscribe(this, std::cref(read_socket->GetHandle()),
                     SocketHandleWaiter::kReadable);
}

void UdpSocketReader::OnDestroy(UdpSocket* socket) {
  UdpSocketImpl* destroyed_socket = static_cast<UdpSocketImpl*>(socket);
  OnDelete(destroyed_socket);
}

void UdpSocketReader::OnDelete(UdpSocketImpl* socket,
                               bool disable_locking_for_testing) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase(sockets_, socket);
  }

  waiter_->OnHandleDeletion(this, std::cref(socket->GetHandle()),
                            disable_locking_for_testing);
}

bool UdpSocketReader::IsMappedReadForTesting(UdpSocketImpl* socket) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return Contains(sockets_, socket);
}

}  // namespace openscreen
