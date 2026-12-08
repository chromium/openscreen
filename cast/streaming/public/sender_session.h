// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_STREAMING_PUBLIC_SENDER_SESSION_H_
#define CAST_STREAMING_PUBLIC_SENDER_SESSION_H_

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cast/common/public/message_port.h"
#include "cast/streaming/capture_configs.h"
#include "cast/streaming/impl/data_session_base.h"
#include "cast/streaming/impl/sender_data_session.h"
#include "cast/streaming/impl/statistics_analyzer.h"
#include "cast/streaming/input.pb.h"
#include "cast/streaming/public/answer_messages.h"
#include "cast/streaming/public/capture_recommendations.h"
#include "cast/streaming/public/data_session.h"
#include "cast/streaming/public/protobuf_messenger.h"
#include "cast/streaming/public/sender.h"
#include "cast/streaming/public/session_config.h"
#include "cast/streaming/public/session_messenger.h"
#include "cast/streaming/public/statistics.h"
#include "cast/streaming/remoting_capabilities.h"
#include "cast/streaming/sender_packet_router.h"
#include "platform/api/udp_socket.h"
#include "platform/api/web_transport.h"
#include "platform/base/ip_address.h"
#include "util/alarm.h"
#include "util/json/json_serialization.h"
#include "util/json/json_value.h"
#include "util/raw_ptr.h"
#include "util/raw_ref.h"

namespace openscreen::cast {

class Environment;
class Sender;

class SenderSession final : private DataSessionBase::Delegate {
 public:
  // Upon successful negotiation, a set of configured senders is constructed
  // for handling audio and video. Note that either sender may be null.
  struct ConfiguredSenders {
    // In practice, we may have 0, 1, or 2 senders configured, depending
    // on if the device supports audio and video, and if we were able to
    // successfully negotiate a sender configuration.
    //
    // If the sender is audio- or video-only, either of the senders
    // may be nullptr. However, in the majority of cases they will be populated.
    std::unique_ptr<Sender> audio_sender;
    AudioCaptureConfig audio_config;

    std::unique_ptr<Sender> video_sender;
    VideoCaptureConfig video_config;

    // True if the receiver confirmed DSCP support for every selected stream
    // in its ANSWER.
    bool receiver_supports_dscp = false;

    // The DSCP value set on the sender's socket, or nullopt if the sender is
    // not marking its packets.
    std::optional<UdpSocket::DscpMode> dscp_mode;
  };

  // Controls when the sender marks its own packets once DSCP has been offered.
  enum class DscpMarking {
    // Only mark if the receiver confirms DSCP support for every selected
    // stream in its ANSWER.
    kRequireReceiverSupport,

    // Always mark once the ANSWER arrives. The receiver's `receiverRtcpDscp`
    // field only describes its own RTCP packets, so the sender does not need
    // it to mark RTP packets.
    kAlways,
  };

  // The consumer should provide a client for handling negotiation events.
  // The client is required to implement a mirroring handler, and may choose
  // to provide a remoting negotiation if it supports remoting.
  // When the negotiation is complete, the appropriate |On*Negotiated| handler
  // is called.
  class Client {
   public:
    // Called when a new set of senders has been negotiated. This may be
    // called multiple times during a session, once for every time Negotiate()
    // is called on the SenderSession object. The negotiation call also includes
    // capture recommendations that can be used by the sender to provide
    // an optimal video stream for the receiver.
    virtual void OnNegotiated(
        const SenderSession* session,
        ConfiguredSenders senders,
        capture_recommendations::Recommendations capture_recommendations) = 0;

    // Called when the receiver's remoting-related capabilities have been
    // determined. The consumer may then determine if they want to switch to
    // remoting.
    //
    // NOTE: if the capabilities response indicates that remoting is not
    // supported, either due to an error or a too-new version of remoting,
    // OnError will be called with the special value of kRemotingNotSupported
    // instead of this method.
    virtual void OnCapabilitiesDetermined(const SenderSession* session,
                                          RemotingCapabilities capabilities) {}

    // Called when the data session negotiated in the last OFFER/ANSWER has
    // been opened with the receiver. Only called if data channels were
    // enabled via Configuration::create_web_transport_client and the
    // receiver accepted them. Always called from its own task, after
    // OnNegotiated(); `data_session` can be used to create channels right
    // away.
    //
    // `data_session` is owned by this SenderSession and stays valid until
    // the first of: OnDataSessionClosed(), OnError() with
    // kSessionInactivityTimeout, the next Negotiate() or NegotiateRemoting()
    // call, or destruction of this SenderSession.
    virtual void OnDataSessionOpened(const SenderSession* session,
                                     DataSession& data_session) {}

    // Called when the data session negotiated in the last OFFER/ANSWER closes,
    // or fails to connect, in which case OnDataSessionOpened() is not called.
    // `error` is ok if the receiver closed it gracefully; otherwise it
    // describes the failure. Data session failures are only reported here,
    // never through OnError(), and don't affect streaming. Not called when
    // the data session is dropped by Negotiate()/NegotiateRemoting(), session
    // inactivity timeout, or destruction of this SenderSession.
    virtual void OnDataSessionClosed(const SenderSession* session,
                                     const Error& error) {}

    // Called whenever an error occurs. Cancels any in progress negotiation
    // and Negotiate()/NegotiateRemoting() must be called again to re-establish
    // streaming.
    //
    // Consumers of this API may care about some of the potential values of
    // `error.code()`, including:
    // * kAnswerTimeout: no ANSWER was received before timeout occurred.
    // * kInvalidAnswer: received an invalid ANSWER.
    // * kNoStreamSelected: the receiver was unable to select a stream.
    // * kMessageTimeout: a generic message timeout occurred, such as
    //   trying to get capabilities.
    // * kRemotingNotSupported: the receiver does not support remoting, or
    //   uses a version that is too new for us.
    // * kSessionInactivityTimeout: no valid RTCP packets were received from
    //   the receiver within `Configuration::session_inactivity_timeout`
    //   (defaulting to `kDefaultSessionInactivityTimeout`) after sending
    //   began.
    virtual void OnError(const SenderSession* session, const Error& error) = 0;

   protected:
    virtual ~Client();
  };

  // Creates the WebTransport client that carries DataChannels.
  using CreateWebTransportClientCallback =
      std::function<std::unique_ptr<WebTransportClient>(TaskRunner&)>;

  // The configuration information required to set up the session.
  struct Configuration {
    // The remote address of the receiver to connect to. NOTE: we do eventually
    // set the remote endpoint on the `environment` object, but only after
    // getting the port information from a successful ANSWER message.
    IPAddress remote_address;

    // The client for notifying of successful negotiations and errors. Required.
    Client& client;

    // The cast environment used to access operating system resources, such
    // as the UDP socket for RTP/RTCP messaging. Required.
    raw_ptr<Environment> environment;

    // The message port used to send streaming control protocol messages.
    raw_ptr<MessagePort> message_port;

    // The message source identifier (e.g. this sender).
    std::string message_source_id;

    // The message destination identifier (e.g. the receiver we are connected
    // to).
    std::string message_destination_id;

    // Whether or not the android RTP value hack should be used (for legacy
    // android devices). For more information, see https://crbug.com/631828.
    bool use_android_rtp_hack = true;

    // If true, allows the sender to negotiate DSCP marking for RTP and RTCP
    // packets, which can help provide Quality-of-Service in some
    // environments. This feature is off by default to allow embedders to opt
    // in and experiment as desired.
    bool enable_dscp = false;

    // When the sender marks its own packets. Only used if `enable_dscp` is
    // true.
    DscpMarking dscp_marking = DscpMarking::kRequireReceiverSupport;

    // Optional override for the UDP socket receive buffer size.
    // If set to > 0, sets SO_RCVBUF on the socket.
    std::optional<size_t> udp_receive_buffer_size;

    // Optional override for the UDP socket send buffer size.
    // If set to > 0, sets SO_SNDBUF on the socket.
    std::optional<size_t> udp_send_buffer_size;

    // If set, enables support for DataChannels backed by WebTransport. Leave
    // unset if the embedder has no WebTransport implementation.
    CreateWebTransportClientCallback create_web_transport_client;

    // Duration without receiving any valid RTCP packets from the receiver
    // after transmission begins before the session times out with
    // `Error::Code::kSessionInactivityTimeout`. Must be strictly positive.
    std::chrono::milliseconds session_inactivity_timeout =
        kDefaultSessionInactivityTimeout;
  };

  // The SenderSession assumes that the passed in client, environment, and
  // message port persist for at least the lifetime of the SenderSession. If
  // one of these classes needs to be reset, a new SenderSession should be
  // created.
  //
  // `message_source_id` and `message_destination_id` are the local and remote
  // ID, respectively, to use when sending or receiving control messages (e.g.,
  // OFFERs or ANSWERs) over the `message_port`. `message_port`'s SetClient()
  // method will be called.
  explicit SenderSession(Configuration config);
  SenderSession(const SenderSession&) = delete;
  SenderSession(SenderSession&&) noexcept = delete;
  SenderSession& operator=(const SenderSession&) = delete;
  SenderSession& operator=(SenderSession&&) = delete;
  ~SenderSession();

  // Starts a mirroring OFFER/ANSWER exchange with the already configured
  // receiver over the message port. The caller should assume any configured
  // senders become invalid when calling this method.
  Error Negotiate(std::vector<AudioCaptureConfig> audio_configs,
                  std::vector<VideoCaptureConfig> video_configs);

  // Remoting negotiation is actually very similar to mirroring negotiation--
  // an OFFER/ANSWER exchange still occurs, however only one audio and video
  // codec should be presented based on the encoding of the media element that
  // should be remoted. Note: the codec fields in `audio_config` and
  // `video_config` are ignored in favor of `kRemote`.
  Error NegotiateRemoting(AudioCaptureConfig audio_config,
                          VideoCaptureConfig video_config);

  // Ask the session to get remoting capabilities from the receiver.
  Error RequestCapabilities();

  // Get the current network usage (in bits per second). This includes all
  // senders managed by this session, and is a best guess based on receiver
  // feedback. Consumers may use this information to throttle capture devices.
  int GetEstimatedNetworkBandwidth() const;

  // Set the client for handling statistics events. Statistics will not be
  // recorded unless this field is set.
  void SetStatsClient(SenderStatsClient* client);

  // Set the callback for handling input events. If set, future negotiations
  // will include support for input events. If not set, the sender will not
  // request input messaging with the receiver.
  // NOTE: resetting the callback to null will not force a renegotiation -- the
  // embedder is responsible for deciding what happens next with the session.
  void SetInputCallback(std::function<void(InputMessage)> callback);

  // Sends an input message to the remote.
  void SendInputMessage(const InputMessage& message);

  // Exposed so embedders can subscribe to and send raw RPC messages (for
  // example, in multi-process embedders like Chrome where RpcMessenger lives
  // in another process across an IPC boundary).
  SenderSessionMessenger& session_messenger() { return messenger_; }

 private:
  // We store the current negotiation, so that when we get an answer from the
  // receiver we can line up the selected streams with the original
  // configuration.
  struct InProcessNegotiation {
    // The offer, which should always be valid if we have an in process
    // negotiation.
    Offer offer;

    // The configs used to derive the offer.
    std::vector<AudioCaptureConfig> audio_configs;
    std::vector<VideoCaptureConfig> video_configs;

    // The sequence number of the OFFER request awaiting an ANSWER.
    int sequence_number = 0;

    // The answer message for this negotiation, which may be invalid if we
    // haven't received an answer yet.
    Answer answer;
  };

  // The state of the session.
  enum class State {
    // Not sending content--may be in the middle of negotiation, or just
    // waiting.
    kIdle,

    // Currently mirroring content to a receiver.
    kStreaming,

    // Currently remoting content to a receiver.
    kRemoting
  };

  // Reset the state and tear down the current negotiation/negotiated mirroring
  // or remoting session. After reset, the SenderSession is still connected to
  // the same `remote_address_`, and the `packet_router_` and sequence number
  // will be unchanged.
  void ResetState();

  // Uses the passed in configs and offer to send an OFFER/ANSWER negotiation
  // and cache the new InProcessNavigation.
  Error StartNegotiation(std::vector<AudioCaptureConfig> audio_configs,
                         std::vector<VideoCaptureConfig> video_configs,
                         Offer offer);

  // Specific message type handler methods.
  void OnAnswer(int sequence_number, ErrorOr<ReceiverMessage> message);
  void OnCapabilitiesResponse(ErrorOr<ReceiverMessage> message);
  void OnInputMessage(ErrorOr<ReceiverMessage> message);

  // Handles an error `message` response from a receiver. If the receiver does
  // not contain any error information, `default_error` will be reported
  // instead.
  void HandleErrorMessage(ReceiverMessage message, const Error& default_error);

  // Used by SelectSenders to generate a sender for a specific stream.
  std::unique_ptr<Sender> CreateSender(Ssrc receiver_ssrc,
                                       const Stream& stream,
                                       RtpPayloadType type);

  // Helper methods for spawning specific senders from the Answer message.
  void SpawnAudioSender(ConfiguredSenders* senders,
                        Ssrc receiver_ssrc,
                        int send_index,
                        int config_index);
  void SpawnVideoSender(ConfiguredSenders* senders,
                        Ssrc receiver_ssrc,
                        int send_index,
                        int config_index);

  // Spawn a set of configured senders from the currently stored negotiation.
  ConfiguredSenders SelectSenders(const Answer& answer);

  // Connects to the data transport advertised in `answer`, if any and if
  // data channels are enabled.
  void InitializeDataSession(const Answer& answer);

  // DataSessionBase::Delegate overrides, called only for `data_session_`.
  // They forward to the Client methods of the same name.
  void OnDataSessionOpened(DataSessionBase* data_session) override;
  void OnDataSessionClosed(DataSessionBase* data_session,
                           const Error& error) override;

  // Arms, extends, or disarms the receiver RTCP inactivity timeout.
  void OnOutboundPacketSent();
  void OnRtcpPacketReceived();
  void DisarmInactivityTimer();
  void OnInactivityTimeout();

  // This session's configuration.
  Configuration config_;

  // The session messenger, which uses the message port for sending control
  // messages. For message formats, see the OFFER/ANSWER message definitions in
  // cast/streaming/public/offer_messages.h and answer_messages.h.
  SenderSessionMessenger messenger_;

  // The INPUT messenger, which uses the session messenger for sending INPUT
  // messages.
  ProtobufMessenger<InputMessage> input_messenger_;

  // The packet router used for RTP/RTCP messaging across all senders. Lazily
  // constructed in SelectSenders() after `config_.environment` has its remote
  // endpoint set so GetMaxPacketSize() observes the receiver's IP address
  // family, and reused across renegotiations.
  std::optional<SenderPacketRouter> packet_router_;

  // Each negotiation has its own sequence number, and the receiver replies
  // with the same sequence number that we send. Each message to the receiver
  // advances our current sequence number.
  int current_sequence_number_ = 0;

  // The current negotiation. If present, we are expected an ANSWER from
  // the receiver. If not present, any provided ANSWERS are rejected.
  std::unique_ptr<InProcessNegotiation> current_negotiation_;

  // The current state of the session. Note that the state is intentionally
  // limited. `kStreaming` or `kRemoting` means that we are either starting
  // a negotiation or actively sending to a receiver.
  State state_ = State::kIdle;

  // Owns a StatisticsCollector, and sends analyzed stats to `stats_client_`.
  // Created when `stats_client_` is set.
  std::unique_ptr<StatisticsAnalyzer> stats_analyzer_;

  // The statistics client for this session. Must be set in order for statistics
  // to be calculated.
  raw_ptr<SenderStatsClient> stats_client_ = nullptr;

  // The data session negotiated by the current OFFER/ANSWER, if any.
  std::unique_ptr<SenderDataSession> data_session_;

  // True once outbound media or RTCP packets have been transmitted for the
  // current negotiation, arming `inactivity_alarm_`.
  bool is_inactivity_timer_armed_ = false;

  // Fires if no valid RTCP packets arrive from the receiver within
  // `config_.session_inactivity_timeout` after transmission begins.
  Alarm inactivity_alarm_;
};  // namespace cast

}  // namespace openscreen::cast

#endif  // CAST_STREAMING_PUBLIC_SENDER_SESSION_H_
