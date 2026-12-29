// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/receiver/application_agent.h"

#include <utility>

#include "cast/common/channel/message_util.h"
#include "cast/common/channel/virtual_connection.h"
#include "cast/common/public/cast_socket.h"
#include "cast/common/public/receiver_info.h"
#include "platform/base/tls_credentials.h"
#include "platform/base/tls_listen_options.h"
#include "util/json/json_helpers.h"
#include "util/json/json_serialization.h"
#include "util/osp_logging.h"

namespace openscreen::cast {
namespace {

// Returns the first app ID for the given `app`, or the empty string if there is
// none.
std::string GetFirstAppId(ApplicationAgent::Application* app) {
  const auto& app_ids = app->GetAppIds();
  return app_ids.empty() ? std::string() : app_ids.front();
}

// Returns the ID to report for the receiver in device info replies: its unique
// ID if it has one, and its discovery instance ID otherwise.
const std::string& GetDeviceId(const ReceiverInfo& receiver_info) {
  return !receiver_info.unique_id.empty() ? receiver_info.unique_id
                                          : receiver_info.GetInstanceId();
}

}  // namespace

ApplicationAgent::ApplicationAgent(
    TaskRunner& task_runner,
    DeviceAuthNamespaceHandler::CredentialsProvider& credentials_provider,
    const std::string& device_uuid,
    std::optional<HeartbeatNamespaceHandler::KeepAliveConfig> heartbeat_config)
    : task_runner_(task_runner),
      auth_handler_(credentials_provider),
      connection_handler_(router_, *this),
      heartbeat_handler_(router_, task_runner, std::move(heartbeat_config)),
      message_port_(router_),
      device_id_(device_uuid) {
  router_.AddHandlerForLocalId(kPlatformReceiverId, this);
  router_.AddHandlerForLocalId(kPlatformTransportId, this);
}

ApplicationAgent::~ApplicationAgent() {
  OSP_CHECK(task_runner_->IsRunningOnTaskRunner());

  idle_screen_app_ = nullptr;  // Prevent re-launching the idle screen app.
  SwitchToApplication({}, {}, nullptr);

  router_.RemoveHandlerForLocalId(kPlatformReceiverId);
  router_.RemoveHandlerForLocalId(kPlatformTransportId);
}

void ApplicationAgent::RegisterApplication(Application* app,
                                           bool auto_launch_for_idle_screen) {
  OSP_CHECK(app);

  for (const std::string& app_id : app->GetAppIds()) {
    OSP_CHECK(!app_id.empty());
    const auto insert_result = registered_applications_.insert({app_id, app});
    // The insert must not fail (prior entry for same key).
    OSP_CHECK(insert_result.second);
  }

  if (auto_launch_for_idle_screen) {
    OSP_CHECK(!idle_screen_app_);
    idle_screen_app_ = app;
    // Launch the idle screen app, if no app was running.
    if (!launched_app_) {
      GoIdle();
    }
  }
}

void ApplicationAgent::UnregisterApplication(Application* app) {
  for (auto it = registered_applications_.begin();
       it != registered_applications_.end();) {
    if (it->second == app) {
      it = registered_applications_.erase(it);
    } else {
      ++it;
    }
  }

  if (idle_screen_app_ == app) {
    idle_screen_app_ = nullptr;
  }

  if (launched_app_ == app) {
    GoIdle();
  }
}

void ApplicationAgent::StopApplicationIfRunning(Application* app) {
  if (launched_app_ == app) {
    GoIdle();
  }
}

void ApplicationAgent::OnConnected(ReceiverSocketFactory* factory,
                                   const IPEndpoint& endpoint,
                                   std::unique_ptr<CastSocket> socket) {
  router_.TakeSocket(this, std::move(socket));
}

void ApplicationAgent::OnError(ReceiverSocketFactory* factory,
                               const Error& error) {
  OSP_LOG_ERROR << "Cast agent received socket factory error: " << error;
}

void ApplicationAgent::OnMessage(VirtualConnectionRouter* router,
                                 CastSocket* socket,
                                 proto::CastMessage message) {
  if (message_port_.GetSocketId() == ToCastSocketId(socket) &&
      !message_port_.source_id().empty() &&
      message_port_.source_id() == message.destination_id()) {
    OSP_CHECK_NE(message_port_.source_id(), kPlatformReceiverId);
    OSP_CHECK_NE(message_port_.source_id(), kPlatformTransportId);
    message_port_.OnMessage(router, socket, std::move(message));
    return;
  }

  if (message.destination_id() != kPlatformReceiverId &&
      message.destination_id() != kPlatformTransportId &&
      message.destination_id() != kBroadcastId) {
    return;  // Message not for us.
  }

  const std::string& ns = message.namespace_();
  if (ns == kAuthNamespace) {
    auth_handler_.OnMessage(router, socket, std::move(message));
    return;
  }

  if (message.payload_type() != proto::CastMessage_PayloadType_STRING) {
    return;
  }

  const ErrorOr<json::Value> request = json::Parse(GetPayload(message));
  if (request.is_error() || request.value().type() != json::objectValue) {
    return;
  }

  json::Value response;
  if (ns == kReceiverNamespace) {
    if (request.value()[kMessageKeyRequestId].isNull()) {
      response = HandleInvalidCommand(request.value());
    } else if (HasType(request.value(), CastMessageType::kGetAppAvailability)) {
      response = HandleGetAppAvailability(request.value());
    } else if (HasType(request.value(), CastMessageType::kGetStatus)) {
      response = HandleGetStatus(request.value());
    } else if (HasType(request.value(), CastMessageType::kLaunch)) {
      response = HandleLaunch(request.value(), socket);
    } else if (HasType(request.value(), CastMessageType::kStop)) {
      response = HandleStop(request.value());
    } else {
      response = HandleInvalidCommand(request.value());
    }
  } else if (ns == kSetupNamespace) {
    if (HasType(request.value(), CastMessageType::kEurekaInfo)) {
      response = HandleEurekaInfo(request.value());
    } else {
      response = HandleInvalidCommand(request.value());
    }
  } else if (ns == kDiscoveryNamespace) {
    if (HasType(request.value(), CastMessageType::kGetDeviceInfo)) {
      response = HandleDeviceInfo(request.value());
    } else {
      response = HandleInvalidCommand(request.value());
    }
  } else {
    // Ignore messages for all other namespaces.
  }

  const std::string reply_source_id = (message.destination_id() == kBroadcastId)
                                          ? std::string(kPlatformReceiverId)
                                          : message.destination_id();
  if (!response.empty()) {
    router_.Send(VirtualConnection{reply_source_id, message.source_id(),
                                   ToCastSocketId(socket)},
                 MakeSimpleUTF8Message(ns, json::Stringify(response).value()));
  }

  // Send another RECEIVER_STATUS if LAUNCH succeeds.
  if (HasType(request.value(), CastMessageType::kLaunch) &&
      HasType(response, CastMessageType::kLaunchStatus)) {
    response = HandleGetStatus(request.value());
    router_.Send(VirtualConnection{reply_source_id, message.source_id(),
                                   ToCastSocketId(socket)},
                 MakeSimpleUTF8Message(ns, json::Stringify(response).value()));
  }
}

bool ApplicationAgent::IsConnectionAllowed(
    const VirtualConnection& virtual_conn) const {
  if (virtual_conn.local_id == kPlatformReceiverId ||
      virtual_conn.local_id == kPlatformTransportId) {
    return true;
  }
  if (!launched_app_ || message_port_.source_id().empty()) {
    // No app currently launched. Or, there is a launched app, but it did not
    // call MessagePort::SetClient() to indicate it wants messages routed to it.
    return false;
  }
  return virtual_conn.local_id == message_port_.source_id();
}

void ApplicationAgent::OnClose(CastSocket* socket) {
  if (message_port_.GetSocketId() == ToCastSocketId(socket)) {
    OSP_VLOG << "Cast agent socket closed.";
    GoIdle();
  }
}

void ApplicationAgent::OnError(CastSocket* socket, const Error& error) {
  if (message_port_.GetSocketId() == ToCastSocketId(socket)) {
    OSP_LOG_ERROR << "Cast agent received socket error: " << error;
    GoIdle(error);
  }
}

json::Value ApplicationAgent::HandleGetAppAvailability(
    const json::Value& request) {
  json::Value response;
  const json::Value& app_ids = request[kMessageKeyAppId];
  if (app_ids.isArray()) {
    response[kMessageKeyRequestId] = request[kMessageKeyRequestId];
    response[kMessageKeyResponseType] = request[kMessageKeyType];
    json::Value& availability = response[kMessageKeyAvailability];
    for (const json::Value& app_id : app_ids) {
      if (app_id.isString()) {
        const auto app_id_str = app_id.asString();
        availability[app_id_str] = registered_applications_.count(app_id_str)
                                       ? kMessageValueAppAvailable
                                       : kMessageValueAppUnavailable;
      }
    }
  }
  return response;
}

json::Value ApplicationAgent::HandleGetStatus(const json::Value& request) {
  json::Value response;
  PopulateReceiverStatus(&response);
  response[kMessageKeyRequestId] = request[kMessageKeyRequestId];
  return response;
}

json::Value ApplicationAgent::HandleDeviceInfo(const json::Value& request) {
  json::Value response;
  PopulateDeviceInfo(&response);
  response[kMessageKeyRequestId] = request[kMessageKeyRequestId];
  return response;
}

json::Value ApplicationAgent::HandleEurekaInfo(const json::Value& request) {
  json::Value response;
  PopulateEurekaInfo(&response);
  response[kMessageKeyEurekaInfoRequestId] =
      request[kMessageKeyEurekaInfoRequestId];
  return response;
}

json::Value ApplicationAgent::HandleLaunch(const json::Value& request,
                                           CastSocket* socket) {
  const json::Value& app_id = request[kMessageKeyAppId];
  Error error;
  if (app_id.isString() && !app_id.asString().empty()) {
    error = SwitchToApplication(app_id.asString(),
                                request[kMessageKeyAppParams], socket);
  } else {
    error = Error(Error::Code::kParameterInvalid, kMessageValueBadParameter);
  }
  json::Value response;
  if (!error.ok()) {
    response[kMessageKeyRequestId] = request[kMessageKeyRequestId];
    response[kMessageKeyType] =
        CastMessageTypeToString(CastMessageType::kLaunchError);
    response[kMessageKeyReason] = error.message();
  } else {
    response[kMessageKeyType] =
        CastMessageTypeToString(CastMessageType::kLaunchStatus);
    response[kMessageKeyLaunchRequestId] = request[kMessageKeyRequestId];
    response[kMessageKeyStatus] = kMessageValueUserAllowed;
  }
  return response;
}

json::Value ApplicationAgent::HandleStop(const json::Value& request) {
  const json::Value& session_id = request[kMessageKeySessionId];
  const bool has_session_id = !session_id.isNull();
  const bool is_already_launched =
      has_session_id && session_id.isString() && launched_app_ &&
      session_id.asString() == launched_app_->GetSessionId();
  if (!has_session_id || is_already_launched) {
    GoIdle();
    return HandleGetStatus(request);
  }

  json::Value response;
  response[kMessageKeyRequestId] = request[kMessageKeyRequestId];
  response[kMessageKeyType] =
      CastMessageTypeToString(CastMessageType::kInvalidRequest);
  response[kMessageKeyReason] = kMessageValueInvalidSessionId;
  return response;
}

json::Value ApplicationAgent::HandleInvalidCommand(const json::Value& request) {
  json::Value response;
  if (request[kMessageKeyRequestId].isNull()) {
    return response;
  }
  response[kMessageKeyRequestId] = request[kMessageKeyRequestId];
  response[kMessageKeyType] =
      CastMessageTypeToString(CastMessageType::kInvalidRequest);
  response[kMessageKeyReason] = kMessageValueInvalidCommand;
  return response;
}

Error ApplicationAgent::SwitchToApplication(std::string app_id,
                                            const json::Value& app_params,
                                            CastSocket* socket,
                                            const Error& stop_error) {
  Error error = Error::Code::kNone;
  Application* desired_app = nullptr;
  Application* fallback_app = nullptr;
  if (!app_id.empty()) {
    const auto it = registered_applications_.find(app_id);
    if (it != registered_applications_.end()) {
      desired_app = it->second;
      if (desired_app != idle_screen_app_) {
        fallback_app = idle_screen_app_.get();
      }
    } else {
      return Error(Error::Code::kItemNotFound, kMessageValueNotFound);
    }
  }

  if (launched_app_ == desired_app) {
    return error;
  }

  if (launched_app_) {
    Application* const app_to_stop = launched_app_;
    launched_app_ = nullptr;
    launched_via_app_id_.clear();
    if (!stop_error.ok()) {
      app_to_stop->StopWithError(stop_error);
    } else {
      app_to_stop->Stop();
    }
    message_port_.SetSocket({});
  }

  if (desired_app) {
    if (socket) {
      message_port_.SetSocket(socket->GetWeakPtr());
    }
    if (desired_app->Launch(app_id, app_params, &message_port_)) {
      launched_app_ = desired_app;
      launched_via_app_id_ = std::move(app_id);
    } else {
      error = Error(Error::Code::kUnknownError, kMessageValueSystemError);
      message_port_.SetSocket({});
    }
  }

  if (!launched_app_ && fallback_app) {
    app_id = GetFirstAppId(fallback_app);
    if (fallback_app->Launch(app_id, {}, &message_port_)) {
      launched_app_ = fallback_app;
      launched_via_app_id_ = std::move(app_id);
    }
  }

  BroadcastReceiverStatus();

  return error;
}

void ApplicationAgent::GoIdle(const Error& stop_error) {
  std::string app_id;
  if (idle_screen_app_) {
    app_id = GetFirstAppId(idle_screen_app_.get());
  }
  SwitchToApplication(app_id, {}, nullptr, stop_error);
}

void ApplicationAgent::PopulateReceiverStatus(json::Value* out) {
  json::Value& message = *out;
  message[kMessageKeyType] =
      CastMessageTypeToString(CastMessageType::kReceiverStatus);
  json::Value& status = message[kMessageKeyStatus];

  if (launched_app_) {
    json::Value& details = status[kMessageKeyApplications][0];
    // If the Application can send/receive messages, the destination for such
    // messages is provided here, in `transportId`. However, the other end must
    // first set up the virtual connection by issuing a CONNECT request.
    // Otherwise, messages will not get routed to the Application by the
    // VirtualConnectionRouter.
    if (!message_port_.source_id().empty()) {
      details[kMessageKeyTransportId] = message_port_.source_id();
    }
    details[kMessageKeySessionId] = launched_app_->GetSessionId();
    details[kMessageKeyAppId] = launched_via_app_id_;
    details[kMessageKeyUniversalAppId] = launched_via_app_id_;
    details[kMessageKeyDisplayName] = launched_app_->GetDisplayName();
    details[kMessageKeyIsIdleScreen] = (launched_app_ == idle_screen_app_);
    details[kMessageKeyLaunchedFromCloud] = false;
    std::vector<std::string> app_namespaces =
        launched_app_->GetSupportedNamespaces();
    json::Value& namespaces =
        (details[kMessageKeyNamespaces] = json::Value(json::arrayValue));
    for (int i = 0, count = app_namespaces.size(); i < count; ++i) {
      namespaces[i][kMessageKeyName] = std::move(app_namespaces[i]);
    }
  }

  status[kMessageKeyUserEq] = json::Value(json::objectValue);

  // Indicate a fixed 100% volume level.
  json::Value& volume = status[kMessageKeyVolume];
  volume[kMessageKeyControlType] = kMessageValueAttenuation;
  volume[kMessageKeyLevel] = 1.0;
  volume[kMessageKeyMuted] = false;
  volume[kMessageKeyStepInterval] = 0.05;
}

void ApplicationAgent::BroadcastReceiverStatus() {
  json::Value message;
  PopulateReceiverStatus(&message);
  message[kMessageKeyRequestId] = json::Value(0);  // Indicates no requestor.
  router_.BroadcastFromLocalPeer(
      kPlatformReceiverId,
      MakeSimpleUTF8Message(kReceiverNamespace,
                            json::Stringify(message).value()));
}

void ApplicationAgent::SetReceiverInfo(ReceiverInfo receiver_info) {
  receiver_info_ = std::move(receiver_info);
}

void ApplicationAgent::PopulateDeviceInfo(json::Value* out) {
  json::Value& message = *out;

  message[kMessageKeyControlNotifications] = 1;
  message[kMessageKeyDeviceCapabilities] = kDefaultDeviceCapabilities;
  message[kMessageKeyDeviceId] = GetDeviceId(receiver_info_);
  message[kMessageKeyDeviceModel] = receiver_info_.model_name;
  message[kMessageKeyFriendlyName] = receiver_info_.friendly_name;
  message[kMessageKeyType] =
      CastMessageTypeToString(CastMessageType::kDeviceInfo);
}

void ApplicationAgent::PopulateEurekaInfo(json::Value* out) {
  json::Value& message = *out;

  json::Value& data = message[kMessageKeyData];
  data[kMessageKeyVersion] = 12;
  data[kMessageKeyName] = receiver_info_.friendly_name;
  data[kMessageKeyTosAccepted] = true;

  json::Value& device_info = data[kMessageKeyDeviceInfo];
  device_info[kMessageKeyManufacturer] = "google";
  device_info[kMessageKeyProductName] = receiver_info_.model_name;
  device_info[kMessageKeySsdpUdn] = GetDeviceId(receiver_info_);

  json::Value& build_info = data[kMessageKeyBuildInfo];
  build_info[kMessageKeyBuildType] = 2;
  build_info[kMessageKeyCastBuildRevision] = "1.0";
  build_info[kMessageKeySystemBuildNumber] = "BUILD_NUMBER";

  message[kMessageKeyResponseCode] = 200;
  message[kMessageKeyResponseString] = "OK";
  message[kMessageKeyType] =
      CastMessageTypeToString(CastMessageType::kEurekaInfo);
}

ApplicationAgent::Application::~Application() = default;

}  // namespace openscreen::cast
