// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_COMMON_CHANNEL_HEARTBEAT_NAMESPACE_HANDLER_H_
#define CAST_COMMON_CHANNEL_HEARTBEAT_NAMESPACE_HANDLER_H_

#include <map>
#include <memory>
#include <optional>

#include "cast/common/channel/cast_message_handler.h"
#include "cast/common/channel/proto/cast_channel.pb.h"
#include "platform/api/task_runner.h"
#include "platform/api/time.h"
#include "util/alarm.h"
#include "util/chrono_helpers.h"
#include "util/raw_ptr.h"
#include "util/raw_ref.h"

namespace openscreen::cast {

class VirtualConnectionRouter;

// Handles CastMessages in the heartbeat namespace by replying with a PONG to
// incoming PING messages on the same socket. When constructed with a TaskRunner
// and KeepAliveConfig, also performs active per-socket keepalive: sends a PING
// after `ping_interval` of inbound silence and reports
// Error::Code::kCastV2PingTimeout on the socket if no message is received
// within `pong_timeout`.
class HeartbeatNamespaceHandler : public CastMessageHandler {
 public:
  static constexpr Clock::duration kDefaultPingInterval = seconds(10);
  static constexpr Clock::duration kDefaultPongTimeout = seconds(10);

  struct KeepAliveConfig {
    // Duration of inbound socket inactivity before sending a PING. Must be
    // greater than zero.
    Clock::duration ping_interval = kDefaultPingInterval;

    // Duration to wait for any inbound message after sending a PING before
    // reporting Error::Code::kCastV2PingTimeout. Must be greater than zero.
    Clock::duration pong_timeout = kDefaultPongTimeout;

    // Clock source used by keepalive alarms. Must not be null.
    ClockNowFunctionPtr now_function = &Clock::now;
  };

  // Passive mode: replies to incoming PING messages without sending proactive
  // PINGs. `vc_router` must outlive this object.
  explicit HeartbeatNamespaceHandler(VirtualConnectionRouter& vc_router);

  // Active keepalive mode when `keep_alive_config` is set, or passive mode when
  // `std::nullopt`. `vc_router` must outlive this object; `task_runner` must
  // outlive this object when `keep_alive_config` is set.
  HeartbeatNamespaceHandler(VirtualConnectionRouter& vc_router,
                            TaskRunner& task_runner,
                            std::optional<KeepAliveConfig> keep_alive_config);

  HeartbeatNamespaceHandler(const HeartbeatNamespaceHandler&) = delete;
  HeartbeatNamespaceHandler& operator=(const HeartbeatNamespaceHandler&) =
      delete;
  ~HeartbeatNamespaceHandler() override;

  // CastMessageHandler overrides.
  void OnMessage(VirtualConnectionRouter* router,
                 CastSocket* socket,
                 proto::CastMessage message) override;

 private:
  friend class VirtualConnectionRouter;

  void OnSocketAdded(int socket_id);
  void OnSocketRemoved(int socket_id);
  void OnSocketActivity(int socket_id);

  void SchedulePing(int socket_id, Alarm& alarm);
  void SendPing(int socket_id);
  void OnPongTimeout(int socket_id);

  const raw_ref<VirtualConnectionRouter> vc_router_;
  const raw_ptr<TaskRunner> task_runner_ = nullptr;
  const std::optional<KeepAliveConfig> keep_alive_config_;
  std::map<int, std::unique_ptr<Alarm>> socket_alarms_;
};

}  // namespace openscreen::cast

#endif  // CAST_COMMON_CHANNEL_HEARTBEAT_NAMESPACE_HANDLER_H_
