// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PLATFORM_IMPL_UDP_SOCKET_READER_H_
#define PLATFORM_IMPL_UDP_SOCKET_READER_H_

#include <map>
#include <mutex>
#include <vector>

#include "platform/api/task_runner.h"
#include "platform/api/time.h"
#include "platform/api/udp_socket.h"
#include "platform/impl/socket_handle.h"
#include "platform/impl/socket_handle_waiter.h"
#include "platform/impl/socket_types.h"
#include "util/raw_ptr.h"
#include "util/raw_ref.h"
#include "util/thread_annotations.h"

namespace openscreen {

// This is the class responsible for watching sockets for readable data, then
// calling the function associated with these sockets once that data is read.
// NOTE: This class will only function as intended while its RunUntilStopped
// method is running.
class UdpSocketReader : public SocketHandleWaiter::Subscriber {
 public:
  using SocketHandleRef = SocketHandleWaiter::SocketHandleRef;

  // Creates a new instance of this object.
  // NOTE: The provided NetworkWaiter must outlive this object.
  explicit UdpSocketReader(SocketHandleWaiter& waiter);
  UdpSocketReader(const UdpSocketReader&) = delete;
  UdpSocketReader(UdpSocketReader&&) noexcept = delete;
  UdpSocketReader& operator=(const UdpSocketReader&) = delete;
  UdpSocketReader& operator=(UdpSocketReader&&) = delete;
  ~UdpSocketReader() override;

  // Waits for `socket` to be readable and then calls the socket's
  // RecieveMessage(...) method to process the available packet.
  // NOTE: The first read on any newly watched socket may be delayed up to 50
  // ms.
  void OnCreate(UdpSocket* socket);

  // Cancels any pending wait on reading `socket`. Following this call, any
  // pending reads will proceed but their associated callbacks will not fire.
  // NOTE: This method will block until a delete is safe.
  // NOTE: If a socket callback is removed in the middle of a wait call, data
  // may be read on this socket and but the callback may not be called. If a
  // socket callback is added in the middle of a wait call, the new socket may
  // not be watched until after this wait call ends.
  virtual void OnDestroy(UdpSocket* socket);

  // SocketHandleWaiter::Subscriber overrides.
  void ProcessReadyHandle(SocketHandleRef handle, uint32_t flags) override;

  // NOTE: we don't subscribe to write events from the socket handle waiter.
  bool HasPendingWrite(SocketHandleRef handle) override;

 protected:
  bool IsMappedReadForTesting(UdpSocketImpl* socket) const;

 private:
  // Helper method to allow for OnDestroy calls without blocking.
  void OnDelete(UdpSocketImpl* socket,
                bool disable_locking_for_testing = false);

  // The set of all sockets that are being read from
  std::vector<raw_ptr<UdpSocketImpl>> sockets_ OSP_GUARDED_BY(mutex_);

  // Mutex to protect against concurrent modification of socket info.
  mutable std::mutex mutex_;

  // NetworkWaiter watching this NetworkReader.
  const raw_ref<SocketHandleWaiter> waiter_;

  friend class TestingUdpSocketReader;
};

}  // namespace openscreen

#endif  // PLATFORM_IMPL_UDP_SOCKET_READER_H_
