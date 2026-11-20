// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_STREAMING_PUBLIC_RECEIVER_SESSION_H_
#define CAST_STREAMING_PUBLIC_RECEIVER_SESSION_H_

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cast/common/public/message_port.h"
#include "cast/streaming/capture_configs.h"
#include "cast/streaming/impl/data_session_base.h"
#include "cast/streaming/impl/receiver_data_session.h"
#include "cast/streaming/impl/receiver_packet_router.h"
#include "cast/streaming/input.pb.h"
#include "cast/streaming/public/constants.h"
#include "cast/streaming/public/data_channel.h"
#include "cast/streaming/public/environment.h"
#include "cast/streaming/public/offer_messages.h"
#include "cast/streaming/public/protobuf_messenger.h"
#include "cast/streaming/public/receiver_constraints.h"
#include "cast/streaming/public/rpc_messenger.h"
#include "cast/streaming/public/session_config.h"
#include "cast/streaming/public/session_messenger.h"
#include "cast/streaming/resolution.h"
#include "cast/streaming/sender_message.h"
#include "platform/base/ip_address.h"
#include "util/alarm.h"
#include "util/raw_ptr.h"
#include "util/raw_ref.h"
#include "util/weak_ptr.h"

namespace openscreen::cast {

class Receiver;

// This class is responsible for listening for streaming requests from Cast
// Sender devices, then negotiating capture constraints and instantiating audio
// and video Receiver objects.
//   The owner of this session is expected to provide a client for
// updates, an environment for getting UDP socket information (as well as
// other OS dependencies), and a set of constraints to be used for
// negotiation.
//
// NOTE: In some cases, the session initialization may be pending waiting for
// the UDP socket to be ready. In this case, the receivers and the answer
// message will not be configured and sent until the UDP socket has finished
// binding.
class ReceiverSession final : public Environment::SocketSubscriber,
                              private DataSessionBase::Delegate {
 public:
  // Upon successful negotiation, a set of configured receivers is constructed
  // for handling audio and video. Note that either receiver may be null.
  struct ConfiguredReceivers {
    // In practice, we may have 0, 1, or 2 receivers configured, depending
    // on if the device supports audio and video, and if we were able to
    // successfully negotiate a receiver configuration.

    // NOTES ON LIFETIMES: The audio and video Receiver pointers are owned by
    // ReceiverSession, not the Client, and references to these pointers must be
    // cleared before a call to Client::OnReceiversDestroying() returns.

    // If the receiver is audio- or video-only, or we failed to negotiate
    // an acceptable session configuration with the sender, then either of the
    // receivers may be nullptr. In this case, the associated config is default
    // initialized and should be ignored.
    raw_ptr<Receiver> audio_receiver;
    AudioCaptureConfig audio_config;

    raw_ptr<Receiver> video_receiver;
    VideoCaptureConfig video_config;

    // Set to true if input events were successfully negotiated for this
    // session.
    bool input_enabled;

    // The ID of the sender that this set of receivers was configured to
    // communicate with.
    std::string sender_id;
  };

  // This struct contains all of the information necessary to begin remoting
  // once we get a remoting request from a Sender.
  struct RemotingNegotiation {
    // The configured receivers set to be used for handling audio and
    // video streams. Unlike in the general streaming case, when we are remoting
    // we don't know the codec and other information about the stream until
    // the sender provices that information through the
    // DemuxerStreamInitializeCallback RPC method.
    ConfiguredReceivers receivers;

    // The RPC messenger to be used for subscribing to remoting proto messages.
    // Owned by the ReceiverSession for the lifetime of the session. Registered
    // callbacks are cleared when `OnReceiversDestroying` is called.
    raw_ptr<RpcMessenger> messenger;
  };

  // The embedder should provide a client for handling connections.
  // When a connection is established, the OnNegotiated callback is called.
  class Client {
   public:
    // Currently we only care about the session ending or being renegotiated,
    // which means that we don't have to tear down as much state.
    enum ReceiversDestroyingReason { kEndOfSession, kRenegotiated };

    // Called when a set of streaming receivers has been negotiated. Both this
    // and `OnRemotingNegotiated` may be called repeatedly as negotiations occur
    // through the life of a session.
    virtual void OnNegotiated(const ReceiverSession* session,
                              ConfiguredReceivers receivers) = 0;

    // Called when a set of remoting receivers has been negotiated. This will
    // only be called if `RemotingConstraints` are provided as part of
    // constructing the ReceiverSession object.
    virtual void OnRemotingNegotiated(const ReceiverSession* session,
                                      RemotingNegotiation negotiation) {}

    // Called immediately preceding the destruction of this session's receivers.
    // If `reason` is `kEndOfSession`, OnNegotiated() will never be called
    // again; if it is `kRenegotiated`, OnNegotiated() will be called again
    // soon with a new set of Receivers to use.
    //
    // Before returning, the implementation must ensure that all references to
    // the Receivers, from the last call to OnNegotiated(), have been cleared.
    virtual void OnReceiversDestroying(const ReceiverSession* session,
                                       ReceiversDestroyingReason reason) = 0;

    // Called whenever an error that the client may care about occurs.
    // Recoverable errors are usually logged by the receiver session instead
    // of reported here. When an active session times out after receiving no
    // valid RTP or RTCP packets for the configured inactivity timeout
    // (defaulting to `kDefaultSessionInactivityTimeout`),
    // `OnReceiversDestroying(session, kEndOfSession)` is invoked first,
    // followed by `OnError()` with `Error::Code::kSessionInactivityTimeout`.
    //
    // The client may destroy the session from within this callback, so the
    // session must not access any of its members after calling it.
    virtual void OnError(const ReceiverSession* session,
                         const Error& error) = 0;

    // Called when the sender opens a new data channel. Only called if data
    // channels were enabled via ReceiverConstraints and negotiated in the
    // OFFER/ANSWER. The delegate must be set on `channel` before returning,
    // or messages that arrived with the channel are dropped. The default
    // implementation drops the channel.
    virtual void OnNewDataChannel(const ReceiverSession* session,
                                  std::unique_ptr<DataChannel> channel) {}

    // Called when the data session negotiated with the sender closes. `error`
    // is ok if the sender closed it gracefully; otherwise it describes the
    // failure. Data session failures are only reported here, never through
    // OnError(), and don't affect streaming. Not called when the data session
    // is dropped by a new OFFER, session inactivity timeout, or destruction of
    // this ReceiverSession. Channels from OnNewDataChannel() move to
    // DataChannel::State::kClosed. A new data session is only set up by a
    // later OFFER.
    virtual void OnDataSessionClosed(const ReceiverSession* session,
                                     const Error& error) {}

    // Called to verify whether a given codec parameter is supported by
    // this client. If not overriden, this always assumes true.
    // This method is used only for secondary matching, e.g.
    // if you don't add VideoCodec::kHevc to the VideoCaptureConfig, then
    // supporting codec parameter "hev1.1.6.L153.B0" does not matter.
    //
    // The codec parameter support callback is optional, however if provided
    // then any offered streams that have a non-empty codec parameter field must
    // match. If a stream does not have a codec parameter, this callback will
    // not be called.
    virtual bool SupportsCodecParameter(const std::string& parameter) {
      return true;
    }

   protected:
    virtual ~Client();
  };

  ReceiverSession(Client& client,
                  Environment& environment,
                  MessagePort& message_port,
                  ReceiverConstraints constraints);
  ReceiverSession(const ReceiverSession&) = delete;
  ReceiverSession(ReceiverSession&&) noexcept = delete;
  ReceiverSession& operator=(const ReceiverSession&) = delete;
  ReceiverSession& operator=(ReceiverSession&&) = delete;
  ~ReceiverSession() override;

  // The RPC messenger for this session. Owned by composition and outlives any
  // individual negotiation. Registered message callbacks are cleared when
  // `OnReceiversDestroying` is called.
  RpcMessenger& rpc_messenger() { return rpc_messenger_; }

  const std::string& session_id() const { return session_id_; }

  // Set the callback for handling input events. If set, future negotiations
  // will include support for input events. If not set, negotiations will not
  // include input event support and further input event messages will be
  // ignored.
  void SetInputCallback(std::function<void(InputMessage)> callback);

  // Sends an input message to the currently negotiated sender.
  void SendInputMessage(const InputMessage& message);

  void SetCustomMessageHandler(
      std::string_view message_namespace,
      ReceiverSessionMessenger::CustomMessageCallback cb);

  // Overrides the duration without valid RTP or RTCP packets before an active
  // session times out with `Error::Code::kSessionInactivityTimeout`. Must be
  // strictly positive. If a session is currently active, reschedules the
  // inactivity timer using the new duration.
  void SetSessionInactivityTimeout(std::chrono::milliseconds timeout);

  ReceiverSessionMessenger* messenger() { return messenger_.get(); }

  // Environment::SocketSubscriber event callbacks.
  void OnSocketReady() override;
  void OnSocketInvalid(const Error& error) override;

 private:
  // In some cases, such as waiting for the UDP socket to be bound, we
  // may have a pending session that cannot start yet. This class provides
  // all necessary info to instantiate a session.
  struct PendingOffer {
    // The cast mode the OFFER was sent for.
    CastMode mode;

    // The sender that provided the OFFER.
    std::string sender_id;

    // The selected audio and video streams, and data transport, from the
    // original OFFER message.
    std::unique_ptr<AudioStream> selected_audio;
    std::unique_ptr<VideoStream> selected_video;
    std::unique_ptr<DataTransport> selected_data;

    // The sequence number of the OFFER that produced these properties.
    int sequence_number;

    // To be valid either the audio or video must be selected, and we must
    // have a sequence number we can reference.
    bool IsValid() const;
  };

  // Specific message type handler methods.
  void OnOffer(const std::string& sender_id, SenderMessage message);
  void OnCapabilitiesRequest(const std::string& sender_id,
                             SenderMessage message);
  void OnRpcMessage(const std::string& sender_id, SenderMessage message);
  void OnInputMessage(const std::string& sender_id, SenderMessage message);

  // Sends an RPC message to the currently negotiated sender.
  void SendRpcMessage(std::vector<uint8_t> message);

  // Selects streams from an offer based on its configuration, and sets
  // them in the session properties.
  void SelectStreams(const Offer& offer, PendingOffer* properties);

  // Creates receivers and sends an appropriate Answer message using the
  // session properties.
  void InitializeSession(const PendingOffer& properties);

  // Used by SpawnReceivers to generate a receiver for a specific stream.
  std::unique_ptr<Receiver> ConstructReceiver(const Stream& stream);

  // Creates a set of configured receivers from a given pair of audio and
  // video streams. NOTE: either audio or video may be null, but not both.
  // `max_video_resolution` is the largest video size the sender may send,
  // based on our ANSWER.
  ConfiguredReceivers SpawnReceivers(const PendingOffer& properties,
                                     const Resolution& max_video_resolution);

  // Starts a WebTransport server for DataChannels on the bound local address,
  // if `properties` selected a data transport.
  void InitializeDataSession(const PendingOffer& properties);

  // DataSessionBase::Delegate overrides, called only for `data_session_`.
  // They forward to the Client methods of the same name.
  void OnNewDataChannel(DataSessionBase* data_session,
                        std::unique_ptr<DataChannel> channel) override;
  void OnDataSessionClosed(DataSessionBase* data_session,
                           const Error& error) override;

  // Creates an ANSWER object. Assumes at least one stream is not nullptr.
  Answer ConstructAnswer(const PendingOffer& properties);

  // Creates a ReceiverCapability version 2 object. This will be deprecated
  // as part of issuetracker.google.com/184429130.
  ReceiverCapability CreateRemotingCapabilityV2();

  // Handles resetting receivers and notifying the client.
  void ResetReceivers(Client::ReceiversDestroyingReason reason);

  // Arms or extends the media packet inactivity timer for an active session
  // using `session_inactivity_timeout_`.
  void ResetInactivityTimer();

  // Tears down the active receivers and notifies the client when no valid RTP
  // or RTCP packets arrive within `session_inactivity_timeout_`.
  void OnInactivityTimeout();

  // Sends an error answer reply and notifies the client of the error.
  void SendErrorAnswerReply(const std::string& sender_id,
                            int sequence_number,
                            const Error& error);

  const raw_ref<Client> client_;
  const raw_ref<Environment> environment_;
  const ReceiverConstraints constraints_;

  // The sender_id of this session.
  const std::string session_id_;

  // The ID of the sender that has the current negotiation. We ignore
  // RPC messages from other senders.
  std::string negotiated_sender_id_;

  // The session messenger used for the lifetime of this session.
  std::unique_ptr<ReceiverSessionMessenger> messenger_;

  // The packet router to be used for all Receivers spawned by this session.
  ReceiverPacketRouter packet_router_;

  // Any session pending while the UDP socket is being bound.
  std::unique_ptr<PendingOffer> pending_offer_;

  // The negotiated receivers we own, clients are notified of destruction
  // through |Client::OnReceiversDestroying|.
  std::unique_ptr<Receiver> current_audio_receiver_;
  std::unique_ptr<Receiver> current_video_receiver_;

  // The RPC messenger used for sending and receiving RPC messages from the
  // remoting protobuf specification.
  RpcMessenger rpc_messenger_;

  // The INPUT messenger, which uses the session messenger for sending INPUT
  // messages.
  ProtobufMessenger<InputMessage> input_messenger_;

  // Whether remoting is currently active on this session.
  bool is_remoting_ = false;

  // Guards against duplicate `OnReceiversDestroying()` calls if the client
  // destroys `this` re-entrantly while receivers are being reset.
  bool is_resetting_receivers_ = false;

  // Set once `OnReceiversDestroying(..., kEndOfSession)` has been signaled
  // (e.g. on inactivity timeout), preventing further negotiations on this
  // session while keeping `messenger_` alive until destruction.
  bool session_ended_ = false;

  // The data session negotiated by the current OFFER/ANSWER, if any.
  std::unique_ptr<ReceiverDataSession> data_session_;

  // Duration without valid RTP or RTCP packets before an active session times
  // out. Initialized from `constraints_.session_inactivity_timeout` and
  // updatable via `SetSessionInactivityTimeout()`.
  std::chrono::milliseconds session_inactivity_timeout_;

  // Fires if an active session receives no valid RTP or RTCP packets within
  // `session_inactivity_timeout_`.
  Alarm inactivity_alarm_;

  // Must be the last member so WeakPtrs are invalidated first on destruction.
  WeakPtrFactory<ReceiverSession> weak_factory_{this};
};

}  // namespace openscreen::cast

#endif  // CAST_STREAMING_PUBLIC_RECEIVER_SESSION_H_
