// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_COMMON_PUBLIC_CAST_SOCKET_H_
#define CAST_COMMON_PUBLIC_CAST_SOCKET_H_

#include <array>
#include <cstddef>
#include <deque>
#include <memory>
#include <vector>

#include "platform/api/tls_connection.h"
#include "util/raw_ptr.h"
#include "util/weak_ptr.h"

namespace openscreen::cast {
namespace proto {
class CastMessage;
}

// Represents a simple message-oriented socket for communicating with the Cast
// V2 protocol.  It isn't thread-safe, so it should only be used on the same
// TaskRunner thread as its TlsConnection.
class CastSocket : public Connection::Client {
 public:
  class Client {
   public:
    // Called when a terminal error on `socket` has occurred.
    virtual void OnError(CastSocket* socket, const Error& error) = 0;

    virtual void OnMessage(CastSocket* socket, proto::CastMessage message) = 0;

   protected:
    virtual ~Client();
  };

  CastSocket(std::unique_ptr<Connection> connection, Client* client);
  ~CastSocket();

  // Maximum serialized bytes buffered in the outbound write queue before
  // Send() returns Error::Code::kAgain.
  static constexpr size_t kMaxQueuedWriteBytes = 1 << 20;  // 1 MiB.

  // Sends `message` immediately unless the underlying TLS connection is
  // write-blocked, in which case `message` will be queued until OnWriteReady()
  // fires. Returns Error::Code::kAgain if queuing `message` would exceed
  // kMaxQueuedWriteBytes. An error will be returned if `message` cannot be
  // serialized for any reason, even while write-blocked.
  //
  // Relies on the underlying Connection upholding the Connection::Send()
  // contract to invoke OnWriteReady() after returning false on transient
  // backpressure.
  //
  // NOTE: Send() does not validate that `message` is well-formed or
  // semantically correct according to the Cast protocol.  Callers should use
  // the functions in {sender,receiver}/channel/message_util.h to construct a
  // valid CastMessage to pass into Send().
  [[nodiscard]] Error Send(const proto::CastMessage& message);

  void SetClient(Client* client);

  std::array<uint8_t, 2> GetSanitizedIpAddress();

  int socket_id() const { return socket_id_; }

  void set_audio_only(bool audio_only) { audio_only_ = audio_only; }
  bool audio_only() const { return audio_only_; }

  // Connection::Client overrides.
  void OnError(Connection* connection, const Error& error) override;
  void OnRead(Connection* connection, std::vector<uint8_t> block) override;
  void OnWriteReady(Connection* connection) override;

  WeakPtr<CastSocket> GetWeakPtr() const { return weak_factory_.GetWeakPtr(); }

 private:
  enum class State : bool {
    kOpen = true,
    kError = false,
  };

  void FlushWriteQueue();

  static int g_next_socket_id_;

  const std::unique_ptr<Connection> connection_;
  raw_ptr<Client> client_;  // May never be null.
  const int socket_id_;
  bool audio_only_ = false;
  std::vector<uint8_t> read_buffer_;
  std::deque<std::vector<uint8_t>> write_queue_;
  size_t queued_write_bytes_ = 0;
  State state_ = State::kOpen;

  WeakPtrFactory<CastSocket> weak_factory_{this};
};

// Returns socket->socket_id() if `socket` is not null, otherwise 0.
constexpr int ToCastSocketId(CastSocket* socket) {
  return socket ? socket->socket_id() : 0;
}

}  // namespace openscreen::cast

#endif  // CAST_COMMON_PUBLIC_CAST_SOCKET_H_
