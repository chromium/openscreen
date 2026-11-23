// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_COMMON_CHANNEL_HEARTBEAT_NAMESPACE_HANDLER_H_
#define CAST_COMMON_CHANNEL_HEARTBEAT_NAMESPACE_HANDLER_H_

#include "cast/common/channel/cast_message_handler.h"
#include "cast/common/channel/proto/cast_channel.pb.h"
#include "util/raw_ref.h"

namespace openscreen::cast {

class VirtualConnectionRouter;

// Handles CastMessages in the heartbeat namespace by replying with a PONG to
// incoming PING messages on the same socket.
class HeartbeatNamespaceHandler : public CastMessageHandler {
 public:
  // `vc_router` must outlive this object.
  explicit HeartbeatNamespaceHandler(VirtualConnectionRouter& vc_router);
  HeartbeatNamespaceHandler(const HeartbeatNamespaceHandler&) = delete;
  HeartbeatNamespaceHandler& operator=(const HeartbeatNamespaceHandler&) =
      delete;
  ~HeartbeatNamespaceHandler() override;

  // CastMessageHandler overrides.
  void OnMessage(VirtualConnectionRouter* router,
                 CastSocket* socket,
                 proto::CastMessage message) override;

 private:
  const raw_ref<VirtualConnectionRouter> vc_router_;
};

}  // namespace openscreen::cast

#endif  // CAST_COMMON_CHANNEL_HEARTBEAT_NAMESPACE_HANDLER_H_
