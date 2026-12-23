// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "platform/impl/tls_connection_posix.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <openssl/ssl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "platform/api/task_runner.h"
#include "platform/base/byte_span.h"
#include "platform/base/error.h"
#include "platform/impl/stream_socket.h"
#include "util/crypto/openssl_util.h"
#include "util/osp_logging.h"

namespace openscreen {

TlsConnectionPosix::TlsConnectionPosix(IPEndpoint local_address,
                                       TaskRunner& task_runner)
    : task_runner_(task_runner),
      socket_(std::make_unique<StreamSocketPosix>(local_address)) {}

TlsConnectionPosix::TlsConnectionPosix(IPAddress::Version version,
                                       TaskRunner& task_runner)
    : task_runner_(task_runner),
      socket_(std::make_unique<StreamSocketPosix>(version)) {}

TlsConnectionPosix::TlsConnectionPosix(std::unique_ptr<StreamSocket> socket,
                                       TaskRunner& task_runner,
                                       bssl::UniquePtr<SSL> ssl)
    : task_runner_(task_runner),
      socket_(std::move(socket)),
      ssl_(std::move(ssl)) {}

TlsConnectionPosix::~TlsConnectionPosix() {
  if (platform_client_) {
    platform_client_->tls_data_router()->DeregisterConnection(this);
  }
  if (ssl_) {
    SSL_shutdown(ssl_.get());
  }
}

void TlsConnectionPosix::TryReceiveMessage() {
  is_write_blocked_by_read_ = false;
  OSP_CHECK(ssl_);
  constexpr int kMaxApplicationDataBytes = 65536;
  std::vector<uint8_t> block(kMaxApplicationDataBytes);
  ClearOpenSSLERRStack(CURRENT_LOCATION);
  const int bytes_read =
      SSL_read(ssl_.get(), block.data(), kMaxApplicationDataBytes);

  // Read operator was not successful, either due to a closed connection,
  // no application data available, an error occurred, or we have to take an
  // action.
  if (bytes_read <= 0) {
    Error error = GetSSLError(ssl_.get(), bytes_read);
    if (!error.ok() && (error != Error::Code::kAgain)) {
      DispatchError(std::move(error));
    }
    return;
  }

  block.resize(bytes_read);

  task_runner_->PostTask([weak_this = weak_factory_.GetWeakPtr(),
                          moved_block = std::move(block)]() mutable {
    if (auto* self = weak_this.get()) {
      if (auto* client = self->client_.get()) {
        client->OnRead(self, std::move(moved_block));
      }
    }
  });
}

void TlsConnectionPosix::SetClient(Client* client) {
  OSP_CHECK(task_runner_->IsRunningOnTaskRunner());
  client_ = client;
}

bool TlsConnectionPosix::Send(ByteView data) {
  OSP_CHECK(task_runner_->IsRunningOnTaskRunner());
  if (buffer_.Push(data)) {
    return true;
  }
  // Mark blocked before retrying Push() so SendAvailableBytes() on the
  // networking thread cannot consume buffer space without seeing
  // `write_blocked_` set.
  write_blocked_.store(true, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (buffer_.Push(data)) {
    write_blocked_.store(false, std::memory_order_relaxed);
    return true;
  }
  return false;
}

IPEndpoint TlsConnectionPosix::GetRemoteEndpoint() const {
  OSP_CHECK(task_runner_->IsRunningOnTaskRunner());

  std::optional<IPEndpoint> endpoint = socket_->remote_address();
  OSP_CHECK(endpoint.has_value());
  return endpoint.value();
}

void TlsConnectionPosix::RegisterConnectionWithDataRouter(
    PlatformClientPosix* platform_client) {
  OSP_CHECK(!platform_client_);
  platform_client_ = platform_client;
  platform_client_->tls_data_router()->RegisterConnection(this);
}

void TlsConnectionPosix::SendAvailableBytes() {
  ByteView sendable_bytes = buffer_.GetReadableRegion();
  if (sendable_bytes.empty()) {
    return;
  }

  ClearOpenSSLERRStack(CURRENT_LOCATION);
  const int result =
      SSL_write(ssl_.get(), sendable_bytes.data(), sendable_bytes.size());
  if (result <= 0) {
    const int error_code = SSL_get_error(ssl_.get(), result);
    // "WANT_READ" is a special case of an "Again" type error, that we want to
    // track separately here since it indicates that the write path is currently
    // blocked for this connection.
    if (error_code == SSL_ERROR_WANT_READ) {
      is_write_blocked_by_read_ = true;
    } else {
      Error result_error = SSLErrorCodeToError(error_code);
      if (!result_error.ok() && (result_error.code() != Error::Code::kAgain)) {
        DispatchError(std::move(result_error));
      }
    }
  } else {
    buffer_.Consume(static_cast<size_t>(result));
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (write_blocked_.exchange(false, std::memory_order_relaxed)) {
      task_runner_->PostTask([weak_this = weak_factory_.GetWeakPtr()]() {
        if (auto* self = weak_this.get()) {
          if (auto* client = self->client_.get()) {
            client->OnWriteReady(self);
          }
        }
      });
    }
  }
}

void TlsConnectionPosix::DispatchError(Error error) {
  task_runner_->PostTask([weak_this = weak_factory_.GetWeakPtr(),
                          moved_error = std::move(error)]() mutable {
    if (auto* self = weak_this.get()) {
      if (auto* client = self->client_.get()) {
        client->OnError(self, std::move(moved_error));
      }
    }
  });
}

}  // namespace openscreen
