// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/standalone_sender/looping_file_cast_agent.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cast/common/channel/message_util.h"
#include "cast/common/channel/proto/cast_channel.pb.h"
#include "cast/common/channel/testing/fake_cast_socket.h"
#include "cast/common/public/cast_streaming_app_ids.h"
#include "cast/common/public/trust_store.h"
#include "cast/standalone_sender/constants.h"
#include "cast/standalone_sender/file_sender.h"
#include "cast/standalone_sender/testing/fake_sender.h"
#include "cast/streaming/public/capture_recommendations.h"
#include "cast/streaming/public/environment.h"
#include "cast/streaming/public/sender_session.h"
#include "cast/streaming/public/statistics.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/test/fake_clock.h"
#include "platform/test/fake_task_runner.h"
#include "util/base64.h"
#include "util/json/json_serialization.h"
#include "util/json/json_value.h"

namespace openscreen::cast {
namespace {

using ::testing::_;

constexpr char kReceiverSessionId[] = "session-123";
constexpr char kReceiverTransportId[] = "transport-456";

proto::CastMessage MakeMessage(std::string source_id,
                               std::string destination_id,
                               std::string_view message_namespace,
                               std::string payload) {
  proto::CastMessage message =
      MakeSimpleUTF8Message(std::string(message_namespace), std::move(payload));
  message.set_source_id(std::move(source_id));
  message.set_destination_id(std::move(destination_id));
  return message;
}

std::string MakeReceiverStatusJson(std::string_view app_id,
                                   std::string_view session_id,
                                   std::string_view transport_id) {
  json::Value app(json::objectValue);
  if (!app_id.empty()) {
    app[kMessageKeyAppId] = std::string(app_id);
  }
  if (!session_id.empty()) {
    app[kMessageKeySessionId] = std::string(session_id);
  }
  if (!transport_id.empty()) {
    app[kMessageKeyTransportId] = std::string(transport_id);
  }
  json::Value apps(json::arrayValue);
  apps.append(std::move(app));

  json::Value status(json::objectValue);
  status[kMessageKeyApplications] = std::move(apps);

  json::Value root(json::objectValue);
  root[kMessageKeyType] =
      CastMessageTypeToString(CastMessageType::kReceiverStatus);
  root[kMessageKeyStatus] = std::move(status);
  return json::Stringify(root).value();
}

std::string MakeEmptyReceiverStatusJson() {
  json::Value status(json::objectValue);
  status[kMessageKeyApplications] = json::Value(json::arrayValue);
  json::Value root(json::objectValue);
  root[kMessageKeyType] =
      CastMessageTypeToString(CastMessageType::kReceiverStatus);
  root[kMessageKeyStatus] = std::move(status);
  return json::Stringify(root).value();
}

std::string MakeInputMessageJson(const InputMessage& input) {
  json::Value root(json::objectValue);
  root["seqNum"] = 1;
  root[kMessageKeyType] = "INPUT";
  root["input"] = base64::Encode(input.SerializeAsString());
  return json::Stringify(root).value();
}

SenderSession::ConfiguredSenders MakeVideoOnlySenders(
    std::vector<Resolution> resolutions) {
  SenderSession::ConfiguredSenders senders;
  senders.video_sender = std::make_unique<FakeSender>();
  senders.video_config.codec = VideoCodec::kVp8;
  senders.video_config.resolutions = std::move(resolutions);
  return senders;
}

class FakeEnvironment : public Environment {
 public:
  FakeEnvironment(ClockNowFunctionPtr now_function, TaskRunner& task_runner)
      : Environment(now_function, task_runner, IPEndpoint{}) {
    SetSocketStateForTesting(SocketState::kReady);
  }
  ~FakeEnvironment() override = default;

  IPEndpoint GetBoundLocalEndpoint() const override {
    return IPEndpoint{IPAddress::kV4LoopbackAddress(), 12345};
  }
  void SendPacket(ByteView packet, PacketMetadata metadata) override {}
  void SendPackets(std::span<const PacketWithMetadata> packets) override {}
  void SetReceiveBufferSize(size_t size) override {}
  void SetSendBufferSize(size_t size) override {}
};

struct FakeFileSenderState {
  int create_count = 0;
  std::vector<Resolution> last_video_resolutions;
  std::optional<double> last_playback_rate;
  int input_message_count = 0;
  int last_input_event_count = 0;
  std::optional<InputMessage::InputType> last_first_input_type;
  std::optional<Clock::time_point> streaming_start_time;
  FileSender::ShutdownCallback last_shutdown_callback;
};

class FakeFileSender : public FileSender {
 public:
  explicit FakeFileSender(FakeFileSenderState& state) : state_(state) {}
  ~FakeFileSender() override = default;

  void SetPlaybackRate(double rate) override {
    state_.last_playback_rate = rate;
  }

  void OnInputMessage(InputMessage message) override {
    ++state_.input_message_count;
    state_.last_input_event_count = message.events_size();
    if (!message.events().empty()) {
      state_.last_first_input_type = message.events(0).type();
    }
  }

  std::optional<Clock::time_point> GetStreamingStartTime() const override {
    return state_.streaming_start_time;
  }

 private:
  FakeFileSenderState& state_;
};

class LoopingFileCastAgentTest : public ::testing::Test {
 protected:
  LoopingFileCastAgentTest()
      : clock_(Clock::now()),
        task_runner_(clock_),
        agent_(std::make_unique<LoopingFileCastAgent>(
            task_runner_,
            CastTrustStore::Create(),
            [this]() { ++shutdown_count_; },
            LoopingFileCastAgent::Dependencies{
                .environment_factory =
                    [this](ClockNowFunctionPtr now_fn,
                           TaskRunner& runner,
                           const IPEndpoint&) {
                      ++env_factory_calls_;
                      return std::make_unique<FakeEnvironment>(now_fn, runner);
                    },
                .file_sender_factory =
                    [this](Environment&,
                           ConnectionSettings,
                           const SenderSession*,
                           SenderSession::ConfiguredSenders senders,
                           FileSender::ShutdownCallback shutdown_cb) {
                      ++file_sender_state_.create_count;
                      file_sender_state_.last_video_resolutions =
                          senders.video_config.resolutions;
                      file_sender_state_.last_shutdown_callback =
                          std::move(shutdown_cb);
                      return std::make_unique<FakeFileSender>(
                          file_sender_state_);
                    },
                .now_function = &FakeClock::now})) {
    EXPECT_CALL(socket_pair_.mock_peer_client, OnMessage(_, _))
        .WillRepeatedly([this](CastSocket*, proto::CastMessage message) {
          peer_received_messages_.push_back(std::move(message));
        });
  }

  ConnectionSettings MakeDefaultSettings() const {
    return ConnectionSettings{
        .receiver_endpoint = socket_pair_.remote_endpoint,
        .path_to_file = "",
        .max_bitrate = kDefaultMaxBitrate,
        .should_include_video = true,
        .should_include_audio = true,
        .use_remoting = false,
        .codec = VideoCodec::kVp8,
    };
  }

  void SendFromPeer(std::string source_id,
                    std::string destination_id,
                    std::string_view ns,
                    std::string payload) {
    ASSERT_TRUE(
        socket_pair_.peer_socket
            ->Send(MakeMessage(std::move(source_id), std::move(destination_id),
                               ns, std::move(payload)))
            .ok());
  }

  void ConfigureAndConnect(ConnectionSettings settings) {
    agent_->Connect(std::move(settings));
    static_cast<SenderSocketFactory::Client*>(agent_.get())
        ->OnConnected(nullptr, socket_pair_.remote_endpoint,
                      std::move(socket_pair_.socket));
  }

  void CompletePlatformConnect() {
    SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kConnectionNamespace,
                 R"({"type":"CONNECTED"})");
  }

  void ConnectAndLaunch(ConnectionSettings settings) {
    ConfigureAndConnect(std::move(settings));
    CompletePlatformConnect();
    peer_received_messages_.clear();
  }

  void ConnectAndLaunchDefault() { ConnectAndLaunch(MakeDefaultSettings()); }

  // Launches a session and leaves the remote app CONNECT pending, saving the
  // generated sender ID in `local_sender_id_`.
  void LaunchAndRequestRemoteConnection(ConnectionSettings settings) {
    const std::string app_id = settings.should_include_video
                                   ? GetCastStreamingAudioVideoAppId()
                                   : GetCastStreamingAudioOnlyAppId();
    ConnectAndLaunch(std::move(settings));
    SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
                 MakeReceiverStatusJson(app_id, kReceiverSessionId,
                                        kReceiverTransportId));
    ASSERT_EQ(1u, peer_received_messages_.size());
    local_sender_id_ = peer_received_messages_[0].source_id();
    peer_received_messages_.clear();
  }

  // Completes launch and opens the remote app virtual connection, leaving the
  // agent with an active SenderSession.
  void LaunchAndOpenRemoteConnection(ConnectionSettings settings) {
    LaunchAndRequestRemoteConnection(std::move(settings));
    SendFromPeer(kReceiverTransportId, local_sender_id_, kConnectionNamespace,
                 R"({"type":"CONNECTED"})");
  }

  // Bypasses `Connect()` so `clock_.Advance()` does not run the posted
  // `socket_factory_.Connect()` task on `FakeTaskRunner`.
  void LaunchSessionWithoutConnectTask() {
    static_cast<SenderSocketFactory::Client*>(agent_.get())
        ->OnConnected(nullptr, socket_pair_.remote_endpoint,
                      std::move(socket_pair_.socket));
    CompletePlatformConnect();
    SendFromPeer(
        kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
        MakeReceiverStatusJson(GetCastStreamingAudioVideoAppId(),
                               kReceiverSessionId, kReceiverTransportId));
    peer_received_messages_.clear();
  }

  const proto::CastMessage* FindMessageWithType(std::string_view ns,
                                                std::string_view type) const {
    const auto it = std::ranges::find_if(
        peer_received_messages_, [ns, type](const proto::CastMessage& msg) {
          if (msg.namespace_() != ns) {
            return false;
          }
          const ErrorOr<json::Value> parsed = json::Parse(GetPayload(msg));
          return parsed.is_value() && parsed.value().isObject() &&
                 parsed.value()[kMessageKeyType].isString() &&
                 parsed.value()[kMessageKeyType].asString() == type;
        });
    return it != peer_received_messages_.end() ? &*it : nullptr;
  }

  FakeClock clock_;
  FakeTaskRunner task_runner_;
  FakeCastSocketPair socket_pair_;
  std::vector<proto::CastMessage> peer_received_messages_;
  FakeFileSenderState file_sender_state_;
  std::string local_sender_id_;
  int shutdown_count_ = 0;
  int env_factory_calls_ = 0;
  std::unique_ptr<LoopingFileCastAgent> agent_;
};

TEST_F(LoopingFileCastAgentTest, DefaultConstructorReturnsNulloptStartTime) {
  LoopingFileCastAgent default_agent(task_runner_, CastTrustStore::Create(),
                                     [] {});
  EXPECT_EQ(std::nullopt, default_agent.GetStreamingStartTime());
}

TEST_F(LoopingFileCastAgentTest, RepliesPongToHeartbeatPing) {
  ConnectAndLaunchDefault();

  constexpr char kPeerTransportId[] = "Tr@n$p0rt-0";
  SendFromPeer(kPeerTransportId, kPeerTransportId, kHeartbeatNamespace,
               R"({"type":"PING"})");

  ASSERT_EQ(1u, peer_received_messages_.size());
  const proto::CastMessage& reply = peer_received_messages_[0];
  EXPECT_EQ(kPeerTransportId, reply.source_id());
  EXPECT_EQ(kPeerTransportId, reply.destination_id());
  EXPECT_EQ(kHeartbeatNamespace, reply.namespace_());
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(reply));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(json::Parse(R"({"type":"PONG"})").value(), parsed.value());
}

TEST_F(LoopingFileCastAgentTest, LaunchesAudioVideoAppOnConnect) {
  ConfigureAndConnect(MakeDefaultSettings());
  ASSERT_EQ(1u, peer_received_messages_.size());
  EXPECT_EQ(kConnectionNamespace, peer_received_messages_[0].namespace_());
  EXPECT_EQ(kPlatformReceiverId, peer_received_messages_[0].destination_id());
  peer_received_messages_.clear();

  CompletePlatformConnect();
  const proto::CastMessage* launch =
      FindMessageWithType(kReceiverNamespace, "LAUNCH");
  ASSERT_NE(nullptr, launch);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*launch));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(GetCastStreamingAudioVideoAppId(),
            parsed.value()[kMessageKeyAppId].asString());
}

TEST_F(LoopingFileCastAgentTest, LaunchesAudioOnlyAppWhenVideoDisabled) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_video = false;
  ConfigureAndConnect(std::move(settings));
  peer_received_messages_.clear();

  CompletePlatformConnect();
  const proto::CastMessage* launch =
      FindMessageWithType(kReceiverNamespace, "LAUNCH");
  ASSERT_NE(nullptr, launch);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*launch));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(GetCastStreamingAudioOnlyAppId(),
            parsed.value()[kMessageKeyAppId].asString());
}

TEST_F(LoopingFileCastAgentTest, ShutsDownWhenPlatformConnectionRejected) {
  ConfigureAndConnect(MakeDefaultSettings());
  peer_received_messages_.clear();

  ASSERT_TRUE(
      socket_pair_.peer_socket
          ->Send(MakeCloseMessage(kPlatformReceiverId, kPlatformSenderId))
          .ok());

  EXPECT_EQ(1, shutdown_count_);
  EXPECT_EQ(nullptr, FindMessageWithType(kReceiverNamespace, "LAUNCH"));
  EXPECT_EQ(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));
}

TEST_F(LoopingFileCastAgentTest,
       ShutdownWhilePlatformConnectPendingCancelsGracefully) {
  ConfigureAndConnect(MakeDefaultSettings());
  peer_received_messages_.clear();

  static_cast<VirtualConnectionRouter::SocketErrorHandler*>(agent_.get())
      ->OnClose(nullptr);

  EXPECT_EQ(1, shutdown_count_);
  EXPECT_EQ(nullptr, FindMessageWithType(kReceiverNamespace, "LAUNCH"));
  EXPECT_EQ(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));
}

TEST_F(LoopingFileCastAgentTest, IgnoresSecondConnectionWhenAlreadyConnected) {
  ConnectAndLaunchDefault();

  FakeCastSocketPair second_pair;
  EXPECT_CALL(second_pair.mock_peer_client, OnMessage(_, _)).Times(0);
  static_cast<SenderSocketFactory::Client*>(agent_.get())
      ->OnConnected(nullptr, second_pair.remote_endpoint,
                    std::move(second_pair.socket));
  EXPECT_TRUE(peer_received_messages_.empty());
  EXPECT_EQ(0, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest,
       PreconfiguredSessionBypassesLaunchAndSendsOffer) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.preconfigured_session_info =
      ConnectionSettings::PreconfiguredSessionInfo{kReceiverTransportId,
                                                   kReceiverSessionId};
  ConfigureAndConnect(std::move(settings));

  ASSERT_EQ(1u, peer_received_messages_.size());
  EXPECT_EQ(kConnectionNamespace, peer_received_messages_[0].namespace_());
  EXPECT_EQ(kReceiverTransportId, peer_received_messages_[0].destination_id());
  const std::string local_sender_id = peer_received_messages_[0].source_id();
  peer_received_messages_.clear();

  SendFromPeer(kReceiverTransportId, local_sender_id, kConnectionNamespace,
               R"({"type":"CONNECTED"})");

  EXPECT_EQ(1, env_factory_calls_);
  EXPECT_NE(nullptr, FindMessageWithType(kCastWebrtcNamespace, "OFFER"));
}

TEST_F(LoopingFileCastAgentTest,
       PreconfiguredSessionRequestStopSkipsStopMessage) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.preconfigured_session_info =
      ConnectionSettings::PreconfiguredSessionInfo{kReceiverTransportId,
                                                   kReceiverSessionId};
  ConfigureAndConnect(std::move(settings));
  peer_received_messages_.clear();

  agent_->RequestStop();
  EXPECT_EQ(1, shutdown_count_);
  EXPECT_EQ(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));
}

TEST_F(LoopingFileCastAgentTest,
       ReceiverStatusOpensRemoteConnectionAndSendsMirroringOffer) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());

  EXPECT_EQ(1, env_factory_calls_);
  const proto::CastMessage* offer =
      FindMessageWithType(kCastWebrtcNamespace, "OFFER");
  ASSERT_NE(nullptr, offer);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*offer));
  ASSERT_TRUE(parsed.is_value());
  const json::Value& offer_body = parsed.value()["offer"];
  EXPECT_EQ("mirroring", offer_body["castMode"].asString());
  EXPECT_EQ(2u, offer_body["supportedStreams"].size());
}

TEST_F(LoopingFileCastAgentTest, AcceptsBroadcastReceiverStatus) {
  ConnectAndLaunchDefault();

  SendFromPeer(
      kPlatformReceiverId, kBroadcastId, kReceiverNamespace,
      MakeReceiverStatusJson(GetCastStreamingAudioVideoAppId(),
                             kReceiverSessionId, kReceiverTransportId));

  ASSERT_EQ(1u, peer_received_messages_.size());
  EXPECT_EQ(kConnectionNamespace, peer_received_messages_[0].namespace_());
  EXPECT_EQ(kReceiverTransportId, peer_received_messages_[0].destination_id());
}

TEST_F(LoopingFileCastAgentTest, VideoOnlyMirroringOfferOmitsAudioStream) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_audio = false;
  LaunchAndOpenRemoteConnection(std::move(settings));

  const proto::CastMessage* offer =
      FindMessageWithType(kCastWebrtcNamespace, "OFFER");
  ASSERT_NE(nullptr, offer);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*offer));
  ASSERT_TRUE(parsed.is_value());
  const json::Value& streams = parsed.value()["offer"]["supportedStreams"];
  ASSERT_EQ(1u, streams.size());
  EXPECT_EQ("video_source", streams[0]["type"].asString());
}

TEST_F(LoopingFileCastAgentTest, RemotingModeSendsRemotingOffer) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.use_remoting = true;
  LaunchAndOpenRemoteConnection(std::move(settings));

  const proto::CastMessage* offer =
      FindMessageWithType(kCastWebrtcNamespace, "OFFER");
  ASSERT_NE(nullptr, offer);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*offer));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ("remoting", parsed.value()["offer"]["castMode"].asString());
}

TEST_F(LoopingFileCastAgentTest, SendsStopWhenRemoteAppConnectionRejected) {
  LaunchAndRequestRemoteConnection(MakeDefaultSettings());

  ASSERT_TRUE(
      socket_pair_.peer_socket
          ->Send(MakeCloseMessage(kReceiverTransportId, local_sender_id_))
          .ok());

  EXPECT_EQ(0, shutdown_count_);
  const proto::CastMessage* stop =
      FindMessageWithType(kReceiverNamespace, "STOP");
  ASSERT_NE(nullptr, stop);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*stop));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(kReceiverSessionId,
            parsed.value()[kMessageKeySessionId].asString());
}

TEST_F(LoopingFileCastAgentTest,
       ShutdownWhileRemoteConnectPendingCancelsGracefully) {
  LaunchAndRequestRemoteConnection(MakeDefaultSettings());

  static_cast<VirtualConnectionRouter::SocketErrorHandler*>(agent_.get())
      ->OnClose(nullptr);

  EXPECT_EQ(1, shutdown_count_);
  EXPECT_EQ(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));
}

TEST_F(LoopingFileCastAgentTest,
       IgnoresDuplicateReceiverStatusOnceRemoteConnected) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());
  peer_received_messages_.clear();

  SendFromPeer(
      kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
      MakeReceiverStatusJson(GetCastStreamingAudioVideoAppId(),
                             kReceiverSessionId, kReceiverTransportId));

  EXPECT_TRUE(peer_received_messages_.empty());
  EXPECT_EQ(0, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, IgnoresNonMatchingReceiverStatusBeforeLaunch) {
  ConnectAndLaunchDefault();

  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               MakeReceiverStatusJson("E8C28D3C", "other-session", "other-t"));

  EXPECT_TRUE(peer_received_messages_.empty());
  EXPECT_EQ(0, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest,
       ShutsDownWhenLaunchedAppStopsInReceiverStatus) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());
  peer_received_messages_.clear();

  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               MakeEmptyReceiverStatusJson());

  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, ShutsDownOnLaunchError) {
  ConnectAndLaunchDefault();

  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               R"({"type":"LAUNCH_ERROR","reason":"NOT_FOUND"})");

  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest,
       IgnoresInvalidRequestMalformedJsonAndUnrelatedMessages) {
  ConnectAndLaunchDefault();

  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               R"({"type":"INVALID_REQUEST","reason":"INVALID_PARAMS"})");
  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               "not-valid-json");
  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               "[]");
  SendFromPeer(kPlatformReceiverId, "someone-else", kReceiverNamespace,
               R"({"type":"LAUNCH_ERROR"})");

  proto::CastMessage binary_message;
  binary_message.set_protocol_version(kDefaultOutgoingMessageVersion);
  binary_message.set_source_id(kPlatformReceiverId);
  binary_message.set_destination_id(kPlatformSenderId);
  binary_message.set_namespace_(kReceiverNamespace);
  binary_message.set_payload_type(proto::CastMessage::BINARY);
  binary_message.set_payload_binary("not-json");
  ASSERT_TRUE(socket_pair_.peer_socket->Send(binary_message).ok());

  EXPECT_EQ(0, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, ShutsDownWhenReceiverStatusMissingSessionId) {
  ConnectAndLaunchDefault();

  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               MakeReceiverStatusJson(GetCastStreamingAudioVideoAppId(), "",
                                      kReceiverTransportId));

  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest,
       SendsStopWhenReceiverStatusMissingTransportId) {
  ConnectAndLaunchDefault();

  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               MakeReceiverStatusJson(GetCastStreamingAudioVideoAppId(),
                                      kReceiverSessionId, ""));

  EXPECT_EQ(0, shutdown_count_);
  const proto::CastMessage* stop =
      FindMessageWithType(kReceiverNamespace, "STOP");
  ASSERT_NE(nullptr, stop);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*stop));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(kReceiverSessionId,
            parsed.value()[kMessageKeySessionId].asString());
}

TEST_F(LoopingFileCastAgentTest,
       SendsStopWhenReceiverStatusReportsDifferentSessionId) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());
  peer_received_messages_.clear();

  SendFromPeer(
      kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
      MakeReceiverStatusJson(GetCastStreamingAudioVideoAppId(),
                             "different-session", kReceiverTransportId));

  EXPECT_EQ(0, shutdown_count_);
  const proto::CastMessage* stop =
      FindMessageWithType(kReceiverNamespace, "STOP");
  ASSERT_NE(nullptr, stop);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*stop));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(kReceiverSessionId,
            parsed.value()[kMessageKeySessionId].asString());
}

TEST_F(LoopingFileCastAgentTest,
       RequestStopSendsStopAndShutsDownOnReceiverConfirmation) {
  LaunchSessionWithoutConnectTask();

  agent_->RequestStop();
  EXPECT_EQ(0, shutdown_count_);
  ASSERT_NE(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));

  SendFromPeer(kPlatformReceiverId, kPlatformSenderId, kReceiverNamespace,
               MakeEmptyReceiverStatusJson());
  EXPECT_EQ(1, shutdown_count_);

  // Advancing past the STOP ack timeout does not invoke shutdown a second time.
  clock_.Advance(std::chrono::seconds(1));
  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, RequestStopForcesShutdownAfterAckTimeout) {
  LaunchSessionWithoutConnectTask();

  agent_->RequestStop();
  EXPECT_EQ(0, shutdown_count_);
  ASSERT_NE(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));

  clock_.Advance(std::chrono::milliseconds(499));
  EXPECT_EQ(0, shutdown_count_);

  clock_.Advance(std::chrono::milliseconds(1));
  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, RequestStopIsIdempotentWhileAwaitingAck) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());
  peer_received_messages_.clear();

  agent_->RequestStop();
  ASSERT_NE(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));
  const size_t messages_after_first_stop = peer_received_messages_.size();
  agent_->RequestStop();

  EXPECT_EQ(messages_after_first_stop, peer_received_messages_.size());
  EXPECT_EQ(0, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest,
       RequestStopBeforeSessionLaunchedShutsDownImmediately) {
  ConnectAndLaunchDefault();

  agent_->RequestStop();
  EXPECT_EQ(1, shutdown_count_);
  EXPECT_EQ(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));
}

TEST_F(LoopingFileCastAgentTest,
       DestructorSendsBestEffortStopWhenSessionActive) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());
  peer_received_messages_.clear();

  agent_.reset();

  const proto::CastMessage* stop =
      FindMessageWithType(kReceiverNamespace, "STOP");
  ASSERT_NE(nullptr, stop);
  const ErrorOr<json::Value> parsed = json::Parse(GetPayload(*stop));
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(kReceiverSessionId,
            parsed.value()[kMessageKeySessionId].asString());
}

TEST_F(LoopingFileCastAgentTest, ShutsDownOnSocketFactoryError) {
  static_cast<SenderSocketFactory::Client*>(agent_.get())
      ->OnError(nullptr, socket_pair_.remote_endpoint,
                Error(Error::Code::kConnectionFailed));
  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, ShutsDownOnSocketClose) {
  ConnectAndLaunchDefault();
  static_cast<VirtualConnectionRouter::SocketErrorHandler*>(agent_.get())
      ->OnClose(nullptr);
  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, ShutsDownOnSocketError) {
  ConnectAndLaunchDefault();
  static_cast<VirtualConnectionRouter::SocketErrorHandler*>(agent_.get())
      ->OnError(nullptr, Error(Error::Code::kSocketClosedFailure));
  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, RequestsStopOnSenderSessionError) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());
  peer_received_messages_.clear();

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnError(nullptr, Error(Error::Code::kAnswerTimeout));
  EXPECT_EQ(0, shutdown_count_);
  EXPECT_NE(nullptr, FindMessageWithType(kReceiverNamespace, "STOP"));
}

TEST_F(LoopingFileCastAgentTest, GetStreamingStartTimeNulloptBeforeStreaming) {
  EXPECT_EQ(std::nullopt, agent_->GetStreamingStartTime());
}

TEST_F(LoopingFileCastAgentTest, IsConnectionAllowedReturnsTrue) {
  const VirtualConnection conn{kPlatformSenderId, kPlatformReceiverId, 1};
  EXPECT_TRUE(
      static_cast<const ConnectionNamespaceHandler::VirtualConnectionPolicy*>(
          agent_.get())
          ->IsConnectionAllowed(conn));
}

TEST_F(LoopingFileCastAgentTest,
       OnNegotiatedWithoutVideoSenderDoesNotStartFileSender) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());

  SenderSession::ConfiguredSenders senders;
  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(nullptr, std::move(senders),
                     capture_recommendations::Recommendations{});

  EXPECT_EQ(0, file_sender_state_.create_count);
  EXPECT_EQ(0, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest,
       OnNegotiatedWithoutRequiredAudioSenderDoesNotStartFileSender) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(nullptr, MakeVideoOnlySenders({Resolution{1920, 1080}}),
                     capture_recommendations::Recommendations{});

  EXPECT_EQ(0, file_sender_state_.create_count);
  EXPECT_EQ(0, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest,
       OnNegotiatedSelectsHighestFittingOfferedResolution) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_audio = false;
  LaunchAndOpenRemoteConnection(std::move(settings));

  const Clock::time_point expected_start =
      clock_.now() + std::chrono::milliseconds(42);
  file_sender_state_.streaming_start_time = expected_start;

  capture_recommendations::Recommendations recs;
  recs.video.maximum.width = 1280;
  recs.video.maximum.height = 720;

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(
          nullptr,
          MakeVideoOnlySenders({Resolution{1920, 1080}, Resolution{1280, 720}}),
          recs);

  EXPECT_EQ(1, file_sender_state_.create_count);
  ASSERT_EQ(1u, file_sender_state_.last_video_resolutions.size());
  EXPECT_EQ((Resolution{1280, 720}),
            file_sender_state_.last_video_resolutions[0]);
  EXPECT_EQ(expected_start, agent_->GetStreamingStartTime());
}

TEST_F(LoopingFileCastAgentTest,
       OnNegotiatedClampsToEvenMaxResolutionWhenNoOfferFits) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_audio = false;
  LaunchAndOpenRemoteConnection(std::move(settings));

  capture_recommendations::Recommendations recs;
  recs.video.maximum.width = 1281;
  recs.video.maximum.height = 721;

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(nullptr, MakeVideoOnlySenders({Resolution{1920, 1080}}),
                     recs);

  EXPECT_EQ(1, file_sender_state_.create_count);
  ASSERT_EQ(1u, file_sender_state_.last_video_resolutions.size());
  EXPECT_EQ((Resolution{1280, 720}),
            file_sender_state_.last_video_resolutions[0]);
}

TEST_F(LoopingFileCastAgentTest,
       OnNegotiatedFallsBackToOfferedResolutionWhenMaxInvalid) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_audio = false;
  LaunchAndOpenRemoteConnection(std::move(settings));

  capture_recommendations::Recommendations recs;
  recs.video.maximum.width = 1;
  recs.video.maximum.height = 1;

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(nullptr, MakeVideoOnlySenders({Resolution{1920, 1080}}),
                     recs);

  EXPECT_EQ(1, file_sender_state_.create_count);
  ASSERT_EQ(1u, file_sender_state_.last_video_resolutions.size());
  EXPECT_EQ((Resolution{1920, 1080}),
            file_sender_state_.last_video_resolutions[0]);
}

TEST_F(LoopingFileCastAgentTest,
       RemotingWaitsForOnReadyBeforeStartingFileSender) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_audio = false;
  settings.use_remoting = true;
  LaunchAndOpenRemoteConnection(std::move(settings));

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(nullptr, MakeVideoOnlySenders({Resolution{1920, 1080}}),
                     capture_recommendations::Recommendations{});
  EXPECT_EQ(0, file_sender_state_.create_count);

  static_cast<RemotingSender::Client*>(agent_.get())->OnReady();
  EXPECT_EQ(1, file_sender_state_.create_count);

  static_cast<RemotingSender::Client*>(agent_.get())->OnPlaybackRateChange(0.5);
  EXPECT_EQ(0.5, file_sender_state_.last_playback_rate);
  EXPECT_EQ(0, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest,
       RemotingStartsFileSenderWhenOnReadyPrecedesOnNegotiated) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_audio = false;
  settings.use_remoting = true;
  LaunchAndOpenRemoteConnection(std::move(settings));

  static_cast<RemotingSender::Client*>(agent_.get())->OnReady();
  EXPECT_EQ(0, file_sender_state_.create_count);

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(nullptr, MakeVideoOnlySenders({Resolution{1920, 1080}}),
                     capture_recommendations::Recommendations{});
  EXPECT_EQ(1, file_sender_state_.create_count);
}

TEST_F(LoopingFileCastAgentTest,
       FileSenderShutdownCallbackInvokesAgentShutdownCallback) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_audio = false;
  LaunchAndOpenRemoteConnection(std::move(settings));

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(nullptr, MakeVideoOnlySenders({Resolution{1920, 1080}}),
                     capture_recommendations::Recommendations{});
  ASSERT_TRUE(file_sender_state_.last_shutdown_callback);

  file_sender_state_.last_shutdown_callback();
  EXPECT_EQ(1, shutdown_count_);
}

TEST_F(LoopingFileCastAgentTest, ForwardsInputMessagesToFileSenderWhenEnabled) {
  ConnectionSettings settings = MakeDefaultSettings();
  settings.should_include_audio = false;
  settings.enable_input_events = true;
  LaunchAndOpenRemoteConnection(std::move(settings));

  static_cast<SenderSession::Client*>(agent_.get())
      ->OnNegotiated(nullptr, MakeVideoOnlySenders({Resolution{1920, 1080}}),
                     capture_recommendations::Recommendations{});

  InputMessage input;
  input.set_viewport_width(1920);
  input.set_viewport_height(1080);
  auto* down = input.add_events();
  down->set_type(InputMessage::INPUT_TYPE_MOUSE_DOWN);
  down->mutable_mouse_event()->mutable_location()->set_x(0.5f);
  down->mutable_mouse_event()->mutable_location()->set_y(0.25f);
  input.add_events()->set_type(InputMessage::INPUT_TYPE_MOUSE_UP);
  input.add_events()->set_type(InputMessage::INPUT_TYPE_MOUSE_MOVE);
  input.add_events()->set_type(InputMessage::INPUT_TYPE_KEY_DOWN);

  SendFromPeer(kReceiverTransportId, local_sender_id_, kCastRemotingNamespace,
               MakeInputMessageJson(input));

  EXPECT_EQ(1, file_sender_state_.input_message_count);
  EXPECT_EQ(4, file_sender_state_.last_input_event_count);
  EXPECT_EQ(InputMessage::INPUT_TYPE_MOUSE_DOWN,
            file_sender_state_.last_first_input_type);
}

TEST_F(LoopingFileCastAgentTest,
       OnStatisticsUpdatedSurvivesUpdatesAndShutdown) {
  LaunchAndOpenRemoteConnection(MakeDefaultSettings());

  static_cast<SenderStatsClient*>(agent_.get())
      ->OnStatisticsUpdated(SenderStats{});
  static_cast<SenderStatsClient*>(agent_.get())
      ->OnStatisticsUpdated(SenderStats{});
  static_cast<VirtualConnectionRouter::SocketErrorHandler*>(agent_.get())
      ->OnClose(nullptr);

  EXPECT_EQ(1, shutdown_count_);
}

}  // namespace
}  // namespace openscreen::cast
