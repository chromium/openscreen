// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/channel/heartbeat_namespace_handler.h"

#include <string>
#include <utility>

#include "cast/common/channel/message_util.h"
#include "cast/common/channel/virtual_connection.h"
#include "cast/common/channel/virtual_connection_router.h"
#include "cast/common/public/cast_socket.h"
#include "util/json/json_serialization.h"
#include "util/json/json_value.h"
#include "util/osp_logging.h"

namespace openscreen::cast {

HeartbeatNamespaceHandler::HeartbeatNamespaceHandler(
    VirtualConnectionRouter& vc_router)
    : vc_router_(vc_router) {
  vc_router_->set_heartbeat_namespace_handler(this);
}

HeartbeatNamespaceHandler::~HeartbeatNamespaceHandler() {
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

  static constexpr char kPongPayload[] = R"({"type":"PONG"})";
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

}  // namespace openscreen::cast
