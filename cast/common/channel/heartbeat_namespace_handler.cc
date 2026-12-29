// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/channel/heartbeat_namespace_handler.h"

#include <memory>
#include <string>
#include <utility>

#include "cast/common/channel/message_util.h"
#include "cast/common/channel/virtual_connection.h"
#include "cast/common/channel/virtual_connection_router.h"
#include "cast/common/public/cast_socket.h"
#include "platform/base/error.h"
#include "util/json/json_serialization.h"
#include "util/json/json_value.h"
#include "util/osp_logging.h"

namespace openscreen::cast {
namespace {

constexpr char kPingPayload[] = R"({"type":"PING"})";
constexpr char kPongPayload[] = R"({"type":"PONG"})";

}  // namespace

HeartbeatNamespaceHandler::HeartbeatNamespaceHandler(
    VirtualConnectionRouter& vc_router)
    : vc_router_(vc_router) {
  vc_router_->set_heartbeat_namespace_handler(this);
}

HeartbeatNamespaceHandler::HeartbeatNamespaceHandler(
    VirtualConnectionRouter& vc_router,
    TaskRunner& task_runner,
    std::optional<KeepAliveConfig> keep_alive_config)
    : vc_router_(vc_router),
      task_runner_(keep_alive_config.has_value() ? &task_runner : nullptr),
      keep_alive_config_(std::move(keep_alive_config)) {
  if (keep_alive_config_.has_value()) {
    OSP_CHECK(keep_alive_config_->ping_interval > Clock::duration::zero());
    OSP_CHECK(keep_alive_config_->pong_timeout > Clock::duration::zero());
    OSP_CHECK(keep_alive_config_->now_function);
  }
  vc_router_->set_heartbeat_namespace_handler(this);
}

HeartbeatNamespaceHandler::~HeartbeatNamespaceHandler() {
  socket_alarms_.clear();
  vc_router_->set_heartbeat_namespace_handler(nullptr);
}

void HeartbeatNamespaceHandler::OnMessage(VirtualConnectionRouter* router,
                                          CastSocket* socket,
                                          proto::CastMessage message) {
  if (!socket || message.namespace_() != kHeartbeatNamespace ||
      message.payload_type() != proto::CastMessage::STRING ||
      message.source_id().empty() || message.source_id() == kBroadcastId ||
      message.destination_id().empty()) {
    return;
  }

  const ErrorOr<json::Value> payload = json::Parse(GetPayload(message));
  if (payload.is_error() || !payload.value().isObject() ||
      !HasType(payload.value(), CastMessageType::kPing)) {
    return;
  }

  std::string local_id = message.destination_id() == kBroadcastId
                             ? std::string(kPlatformTransportId)
                             : message.destination_id();
  const Error send_result = vc_router_->Send(
      VirtualConnection{std::move(local_id), message.source_id(),
                        ToCastSocketId(socket)},
      MakeSimpleUTF8Message(kHeartbeatNamespace, kPongPayload));
  if (!send_result.ok()) {
    OSP_DLOG_WARN << "Failed to send heartbeat PONG: " << send_result;
  }
}

void HeartbeatNamespaceHandler::OnSocketAdded(int socket_id) {
  if (!keep_alive_config_.has_value()) {
    return;
  }
  OSP_CHECK(task_runner_);
  auto [it, inserted] = socket_alarms_.try_emplace(socket_id);
  if (inserted) {
    it->second = std::make_unique<Alarm>(keep_alive_config_->now_function,
                                         *task_runner_);
  }
  SchedulePing(socket_id, *it->second);
}

void HeartbeatNamespaceHandler::OnSocketRemoved(int socket_id) {
  socket_alarms_.erase(socket_id);
}

void HeartbeatNamespaceHandler::OnSocketActivity(int socket_id) {
  auto it = socket_alarms_.find(socket_id);
  if (it == socket_alarms_.end()) {
    return;
  }
  SchedulePing(socket_id, *it->second);
}

void HeartbeatNamespaceHandler::SchedulePing(int socket_id, Alarm& alarm) {
  alarm.ScheduleFromNow([this, socket_id] { SendPing(socket_id); },
                        keep_alive_config_->ping_interval);
}

void HeartbeatNamespaceHandler::SendPing(int socket_id) {
  auto it = socket_alarms_.find(socket_id);
  if (it == socket_alarms_.end()) {
    return;
  }

  // Arm the PONG timeout before calling Send() so that if Send() synchronously
  // triggers an inbound reply (rescheduling SchedulePing) or socket removal,
  // we do not overwrite that updated state.
  it->second->ScheduleFromNow([this, socket_id] { OnPongTimeout(socket_id); },
                              keep_alive_config_->pong_timeout);

  const Error send_result = vc_router_->Send(
      VirtualConnection{kPlatformTransportId, kPlatformTransportId, socket_id},
      MakeSimpleUTF8Message(kHeartbeatNamespace, kPingPayload));
  if (!send_result.ok()) {
    OSP_DLOG_WARN << "Failed to send heartbeat PING on socket " << socket_id
                  << ": " << send_result;
  }
}

void HeartbeatNamespaceHandler::OnPongTimeout(int socket_id) {
  // Erase before notifying vc_router_ because TriggerSocketError() calls
  // OnError() -> OnSocketRemoved() and destroys the socket.
  if (socket_alarms_.erase(socket_id) == 0) {
    return;
  }
  OSP_LOG_WARN << "Heartbeat timed out on socket " << socket_id;
  vc_router_->TriggerSocketError(
      socket_id, Error(Error::Code::kCastV2PingTimeout, "Heartbeat timed out"));
}

}  // namespace openscreen::cast
