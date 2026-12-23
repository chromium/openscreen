// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/public/cast_socket.h"

#include <ostream>
#include <utility>

#include "cast/common/channel/message_framer.h"
#include "cast/common/channel/message_util.h"
#include "cast/common/channel/proto/cast_channel.pb.h"
#include "platform/base/byte_span.h"
#include "util/osp_logging.h"

namespace openscreen::cast {

using message_serialization::DeserializeResult;
using proto::CastMessage;

CastSocket::Client::~Client() = default;

CastSocket::CastSocket(std::unique_ptr<Connection> connection, Client* client)
    : connection_(std::move(connection)),
      client_(client),
      socket_id_(g_next_socket_id_++) {
  OSP_CHECK(client);
  connection_->SetClient(this);
}

CastSocket::~CastSocket() {
  connection_->SetClient(nullptr);
}

Error CastSocket::Send(const CastMessage& message) {
  OSP_VLOG << __func__ << ": sending a message. " << ToString(message);
  if (state_ == State::kError) {
    return Error::Code::kSocketClosedFailure;
  }

  ErrorOr<std::vector<uint8_t>> out = message_serialization::Serialize(message);
  if (!out) {
    return out.error();
  }

  std::vector<uint8_t> serialized = std::move(out.value());
  if (write_queue_.empty()) {
    const WeakPtr<CastSocket> self = GetWeakPtr();
    if (connection_->Send(serialized)) {
      return Error::Code::kNone;
    }
    // Connection::Send() may synchronously invoke OnError() on fatal errors
    // (and the client may even destroy `this`).
    if (!self || state_ == State::kError) {
      return Error::Code::kSocketClosedFailure;
    }
  }

  if (serialized.size() > kMaxQueuedWriteBytes - queued_write_bytes_) {
    return Error::Code::kAgain;
  }
  queued_write_bytes_ += serialized.size();
  write_queue_.push_back(std::move(serialized));
  return Error::Code::kNone;
}

void CastSocket::SetClient(Client* client) {
  OSP_CHECK(client);
  client_ = client;
}

std::array<uint8_t, 2> CastSocket::GetSanitizedIpAddress() {
  std::array<uint8_t, 2> result;
  IPEndpoint remote = connection_->GetRemoteEndpoint();
  std::span<const uint8_t> bytes = remote.address.bytes().last<2>();
  std::copy(bytes.begin(), bytes.end(), result.begin());
  return result;
}

void CastSocket::OnError(Connection* connection, const Error& error) {
  state_ = State::kError;
  write_queue_.clear();
  queued_write_bytes_ = 0;
  client_->OnError(this, error);
}

void CastSocket::OnWriteReady(Connection* connection) {
  FlushWriteQueue();
}

void CastSocket::FlushWriteQueue() {
  const WeakPtr<CastSocket> self = GetWeakPtr();
  while (state_ == State::kOpen && !write_queue_.empty()) {
    const std::vector<uint8_t>& next = write_queue_.front();
    if (!connection_->Send(next)) {
      return;
    }
    if (!self || state_ != State::kOpen) {
      return;
    }
    queued_write_bytes_ -= next.size();
    write_queue_.pop_front();
  }
}

void CastSocket::OnRead(Connection* connection, std::vector<uint8_t> block) {
  if (state_ == State::kError) {
    return;
  }
  read_buffer_.insert(read_buffer_.end(), block.begin(), block.end());
  // NOTE: Read as many messages as possible out of `read_buffer_` since we only
  // get one callback opportunity for this.
  const WeakPtr<CastSocket> self = GetWeakPtr();
  do {
    ErrorOr<DeserializeResult> message_or_error =
        message_serialization::TryDeserialize(read_buffer_);
    if (!message_or_error) {
      if (message_or_error.error().code() == Error::Code::kInsufficientBuffer) {
        return;
      }
      OSP_DLOG_ERROR << __func__ << ": failed to deserialize a message. "
                     << message_or_error.error();
      read_buffer_.clear();
      write_queue_.clear();
      queued_write_bytes_ = 0;
      state_ = State::kError;
      client_->OnError(this, message_or_error.error());
      return;
    }
    OSP_VLOG << __func__ << ": read a message. "
             << ToString(message_or_error.value().message);

    read_buffer_.erase(read_buffer_.begin(),
                       read_buffer_.begin() + message_or_error.value().length);
    client_->OnMessage(this, std::move(message_or_error.value().message));
    // The client may have destroyed this socket from within OnMessage().
    if (!self) {
      return;
    }
  } while (!read_buffer_.empty());
}

int CastSocket::g_next_socket_id_ = 1;

}  // namespace openscreen::cast
