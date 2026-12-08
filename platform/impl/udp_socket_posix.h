// Copyright 2018 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PLATFORM_IMPL_UDP_SOCKET_POSIX_H_
#define PLATFORM_IMPL_UDP_SOCKET_POSIX_H_

#include <span>

#include "build/build_config.h"
#include "platform/api/udp_socket.h"
#include "platform/impl/platform_client_posix.h"
#include "platform/impl/socket_handle_posix.h"
#include "util/raw_ptr.h"
#include "util/raw_ref.h"
#include "util/weak_ptr.h"

namespace openscreen {

class SocketAddressPosix;
class UdpSocketReaderPosix;

// Threading: All public methods must be called on the same thread--the one
// executing the TaskRunner. All non-public methods, except ReceiveMessage(),
// are also assumed to be called on that thread.
class UdpSocketPosix : public UdpSocket {
 public:
  // Creates a new UdpSocketPosix. The provided client and task_runner must
  // exist for the duration of this socket's lifetime.
  UdpSocketPosix(TaskRunner& task_runner,
                 Client* client,
                 SocketHandle handle,
                 const IPEndpoint& local_endpoint,
                 PlatformClientPosix* platform_client =
                     PlatformClientPosix::GetInstance());
  UdpSocketPosix(const UdpSocketPosix&) = delete;
  UdpSocketPosix(UdpSocketPosix&&) noexcept = delete;
  UdpSocketPosix& operator=(const UdpSocketPosix&) = delete;
  UdpSocketPosix& operator=(UdpSocketPosix&&) = delete;
  ~UdpSocketPosix() override;

  // Implementations of UdpSocket methods.
  bool IsIPv4() const override;
  bool IsIPv6() const override;
  IPEndpoint GetLocalEndpoint() const override;
  void Bind() override;
  void SetMulticastOutboundInterface(NetworkInterfaceIndex ifindex) override;
  void JoinMulticastGroup(const IPAddress& address,
                          NetworkInterfaceIndex ifindex) override;
  void SendMessage(ByteView data, const IPEndpoint& dest) override;
  void SendMessages(std::span<const ByteView> messages,
                    const IPEndpoint& dest) override;
  void SetDscp(DscpMode mode) override;
  void SetReuseAddress(bool enabled) override;
  void SetReceiveBufferSize(size_t size) override;
  void SetSendBufferSize(size_t size) override;

  const SocketHandle& GetHandle() const;

#if ENABLE_UDP_GSO
  bool is_gso_supported_for_testing() const { return gso_supported_; }
#endif  // ENABLE_UDP_GSO

 protected:
  friend class UdpSocketReaderPosix;

  // Called by UdpSocketReaderPosix to perform a non-blocking read on the socket
  // and then dispatch the packet to this socket's Client. This method is the
  // only one in this class possibly being called from another thread.
  void ReceiveMessage();

 private:
  // Helper to close the socket if `error` is fatal, in addition to dispatching
  // an Error to the `client_`.
  void OnError(Error::Code error);

  bool is_closed() const { return handle_.fd < 0; }
  void Close();
  bool SendSingleMessage(ByteView data, const SocketAddressPosix& dest_address);

#if ENABLE_UDP_GSO
  enum class GsoResult { kSent, kFallbackToMmsg, kError };
  void SendMessagesGso(std::span<const ByteView> messages,
                       const SocketAddressPosix& dest_address);
  GsoResult TrySendMessagesGso(std::span<const ByteView> messages,
                               size_t total_bytes,
                               const SocketAddressPosix& dest_address);
  // Sends `messages` via sendmmsg() (or sendmsg() for a single message).
  // Returns false on a fatal/socket error (already reported via
  // Client::OnSendError()); callers must not re-send `messages` because a
  // prefix of the batch may already have been transmitted.
  bool SendMessagesMmsg(std::span<const ByteView> messages,
                        const SocketAddressPosix& dest_address);
#endif  // ENABLE_UDP_GSO

  // Task runner to use for queuing `client_` callbacks.
  const raw_ref<TaskRunner> task_runner_;

  // Client to use for callbacks. This can be nullptr if the user does not want
  // any callbacks (for example, in the send-only case).
  const raw_ptr<Client> client_;

  // Holds the POSIX file descriptor, or -1 if the socket is closed.
  SocketHandle handle_;

  // Cached value of current local endpoint. This can change (e.g., when the
  // operating system auto-assigns a free local port when Bind() is called). If
  // the port is zero, getsockname() is called to try to resolve it. Once the
  // port is non-zero, it is assumed never to change again.
  mutable IPEndpoint local_endpoint_;

  // The IP version of `local_endpoint_`, which never changes. This is kept
  // separately because it is read from the socket reader thread (in
  // ReceiveMessage()), while `local_endpoint_` may be rewritten on the task
  // runner thread.
  const Version version_;

  // Whether Bind() sets SO_REUSEADDR (and SO_REUSEPORT on Apple platforms).
  bool reuse_address_ = false;

#if ENABLE_UDP_GSO
  bool gso_supported_ = true;
#endif  // ENABLE_UDP_GSO

  WeakPtrFactory<UdpSocketPosix> weak_factory_{this};

  const raw_ptr<PlatformClientPosix> platform_client_;
};

}  // namespace openscreen

#endif  // PLATFORM_IMPL_UDP_SOCKET_POSIX_H_
