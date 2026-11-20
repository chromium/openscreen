// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/streaming/public/sender_session.h"

#include <openssl/rand.h>
#include <stdint.h>

#include <algorithm>
#include <format>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <variant>

#include "cast/streaming/impl/clock_offset_estimator.h"
#include "cast/streaming/impl/message_constants.h"
#include "cast/streaming/impl/sender_impl.h"
#include "cast/streaming/message_fields.h"
#include "cast/streaming/public/capture_recommendations.h"
#include "cast/streaming/public/environment.h"
#include "cast/streaming/public/offer_messages.h"
#include "cast/streaming/public/sender.h"
#include "cast/streaming/sender_message.h"
#include "util/crypto/random_bytes.h"
#include "util/json/json_helpers.h"
#include "util/json/json_serialization.h"
#include "util/no_destructor.h"
#include "util/osp_logging.h"

namespace openscreen::cast {

namespace {
// Default error message for a bad CAPABILITIES_RESPONSE message.
const Error& InvalidCapabilitiesResponseError() {
  static const openscreen::NoDestructor<Error> kError(
      Error::Code::kRemotingNotSupported,
      "Invalid CAPABILITIES_RESPONSE message, assuming remoting is not "
      "supported");
  return *kError;
}

// Default error message for a bad ANSWER message.
const Error& InvalidAnswerError() {
  static const openscreen::NoDestructor<Error> kError(
      Error::Code::kInvalidAnswer, "Invalid ANSWER message.");
  return *kError;
}

// Error message for an ANSWER timeout.
const Error& AnswerTimeoutError() {
  static const openscreen::NoDestructor<Error> kError(
      Error::Code::kAnswerTimeout,
      "Didn't receive an ANSWER message before timeout.");
  return *kError;
}

// Default error message for a bad INPUT message.
const Error& InvalidInputError() {
  static const openscreen::NoDestructor<Error> kError(
      Error::Code::kJsonParseError, "Invalid INPUT message.");
  return *kError;
}

// Returns DSCP suggestions based on Table 1 in RFC 8837.
// https://datatracker.ietf.org/doc/html/rfc8837#name-dscp-mappings
UdpSocket::DscpMode GetDscpSuggestion(bool has_audio, bool has_video) {
  if (has_video) {
    // Whether or not we have audio, use Assured Forwarding with
    // lowest level drop precedence (AF1).
    return UdpSocket::DscpMode::kAF41;
  } else if (has_audio) {
    // If this is an audio only session, the spec indicates that Expedited
    // Forwarding (EF) should be used.
    return UdpSocket::DscpMode::kEF;
  }

  // No audio or video means no session, which means this function should not be
  // called.
  OSP_NOTREACHED();
}

std::optional<int> ToWire(std::optional<UdpSocket::DscpMode> mode) {
  if (mode) {
    return static_cast<int>(mode.value());
  }
  return std::nullopt;
}

AudioStream CreateStream(int index,
                         const AudioCaptureConfig& config,
                         bool use_android_rtp_hack,
                         std::optional<UdpSocket::DscpMode> dscp_mode,
                         bool /* supports_input_events */) {
  return AudioStream{
      Stream{index, Stream::Type::kAudioSource, config.channels,
             GetPayloadType(config.codec, use_android_rtp_hack),
             GenerateSsrc(true /*high_priority*/), config.target_playout_delay,
             GenerateRandomBytes16(), GenerateRandomBytes16(),
             true /* receiver_rtcp_event_log */, ToWire(dscp_mode),
             config.sample_rate, config.codec_parameter},
      config.codec, std::max(config.bit_rate, kDefaultAudioMinBitRate)};
}

VideoStream CreateStream(int index,
                         const VideoCaptureConfig& config,
                         bool use_android_rtp_hack,
                         std::optional<UdpSocket::DscpMode> dscp_mode,
                         bool supports_input_events) {
  constexpr int kVideoStreamChannelCount = 1;
  std::vector<std::string> rtp_extensions;
  if (supports_input_events) {
    rtp_extensions.push_back(kInputEventsRtpExtension);
  }
  return VideoStream{
      Stream{index, Stream::Type::kVideoSource, kVideoStreamChannelCount,
             GetPayloadType(config.codec, use_android_rtp_hack),
             GenerateSsrc(false /*high_priority*/), config.target_playout_delay,
             GenerateRandomBytes16(), GenerateRandomBytes16(),
             true /* receiver_rtcp_event_log */, ToWire(dscp_mode),
             kRtpVideoTimebase, config.codec_parameter,
             std::move(rtp_extensions)},
      config.codec,
      config.max_frame_rate,
      (config.max_bit_rate >= kDefaultVideoMinBitRate)
          ? config.max_bit_rate
          : kDefaultVideoMaxBitRate,
      {},  //  protection
      {},  //  profile
      {},  //  protection
      config.resolutions,
      {} /* error_recovery mode, always "castv2" */
  };
}

template <typename S, typename C>
void CreateStreamList(int offset_index,
                      std::span<const C> configs,
                      bool use_android_rtp_hack,
                      std::optional<UdpSocket::DscpMode> dscp_mode,
                      bool supports_input_events,
                      std::vector<S>* out) {
  out->reserve(configs.size());
  for (size_t i = 0; i < configs.size(); ++i) {
    out->emplace_back(CreateStream(i + offset_index, configs[i],
                                   use_android_rtp_hack, dscp_mode,
                                   supports_input_events));
  }
}

// Options for creating an OFFER, derived from the session's configuration.
struct OfferOptions {
  bool use_android_rtp_hack = false;
  bool enable_dscp = false;
  bool supports_input_events = false;
  // Ignored for remoting OFFERs.
  bool enable_data_channels = false;
};

Offer CreateMirroringOffer(std::span<const AudioCaptureConfig> audio_configs,
                           std::span<const VideoCaptureConfig> video_configs,
                           const OfferOptions& options) {
  Offer offer;
  offer.cast_mode = CastMode::kMirroring;

  const bool has_audio = !audio_configs.empty();
  const bool has_video = !video_configs.empty();
  std::optional<UdpSocket::DscpMode> dscp_mode;
  if (options.enable_dscp) {
    dscp_mode = GetDscpSuggestion(has_audio, has_video);
  }

  // NOTE here: IDs will always follow the pattern:
  // [0.. audio streams... N - 1][N.. video streams.. K]
  CreateStreamList(0, audio_configs, options.use_android_rtp_hack, dscp_mode,
                   options.supports_input_events, &offer.audio_streams);
  CreateStreamList(audio_configs.size(), video_configs,
                   options.use_android_rtp_hack, dscp_mode,
                   options.supports_input_events, &offer.video_streams);

  if (options.enable_data_channels) {
    offer.data_transport =
        DataTransport{.protocol = DataTransportProtocol::kWebTransport};
  }

  return offer;
}

Offer CreateRemotingOffer(const AudioCaptureConfig& audio_config,
                          const VideoCaptureConfig& video_config,
                          const OfferOptions& options) {
  Offer offer;
  offer.cast_mode = CastMode::kRemoting;

  std::optional<UdpSocket::DscpMode> dscp_mode;
  if (options.enable_dscp) {
    dscp_mode = GetDscpSuggestion(true, true);
  }

  AudioStream audio_stream =
      CreateStream(0, audio_config, options.use_android_rtp_hack, dscp_mode,
                   options.supports_input_events);
  audio_stream.codec = AudioCodec::kNotSpecified;
  audio_stream.stream.rtp_payload_type =
      GetPayloadType(AudioCodec::kNotSpecified, options.use_android_rtp_hack);
  offer.audio_streams.push_back(std::move(audio_stream));

  VideoStream video_stream =
      CreateStream(1, video_config, options.use_android_rtp_hack, dscp_mode,
                   options.supports_input_events);
  video_stream.codec = VideoCodec::kNotSpecified;
  video_stream.stream.rtp_payload_type =
      GetPayloadType(VideoCodec::kNotSpecified, options.use_android_rtp_hack);
  offer.video_streams.push_back(std::move(video_stream));

  return offer;
}

bool IsValidAudioCaptureConfig(const AudioCaptureConfig& config) {
  return config.channels >= 1 && config.bit_rate >= 0;
}

// We don't support resolutions below our minimums.
bool IsSupportedResolution(const Resolution& resolution) {
  return resolution.width >= kMinVideoWidth &&
         resolution.height >= kMinVideoHeight;
}

bool IsValidVideoCaptureConfig(const VideoCaptureConfig& config) {
  return config.max_frame_rate.is_positive() &&
         ((config.max_bit_rate == 0) ||
          (config.max_bit_rate >= kDefaultVideoMinBitRate)) &&
         !config.resolutions.empty() &&
         std::all_of(config.resolutions.begin(), config.resolutions.end(),
                     IsSupportedResolution);
}

bool AreAllValid(const std::vector<AudioCaptureConfig>& audio_configs,
                 const std::vector<VideoCaptureConfig>& video_configs) {
  return std::all_of(audio_configs.begin(), audio_configs.end(),
                     IsValidAudioCaptureConfig) &&
         std::all_of(video_configs.begin(), video_configs.end(),
                     IsValidVideoCaptureConfig);
}

RemotingCapabilities ToCapabilities(const ReceiverCapability& capability) {
  RemotingCapabilities out;
  for (MediaCapability c : capability.media_capabilities) {
    switch (c) {
      case MediaCapability::kAudio:
        out.audio.push_back(AudioCapability::kBaselineSet);
        break;
      case MediaCapability::kAac:
        out.audio.push_back(AudioCapability::kAac);
        break;
      case MediaCapability::kOpus:
        out.audio.push_back(AudioCapability::kOpus);
        break;
      case MediaCapability::k4k:
        out.video.push_back(VideoCapability::kSupports4k);
        break;
      case MediaCapability::kH264:
        out.video.push_back(VideoCapability::kH264);
        break;
      case MediaCapability::kVp8:
        out.video.push_back(VideoCapability::kVp8);
        break;
      case MediaCapability::kVp9:
        out.video.push_back(VideoCapability::kVp9);
        break;
      case MediaCapability::kHevc:
        out.video.push_back(VideoCapability::kHevc);
        break;
      case MediaCapability::kAv1:
        out.video.push_back(VideoCapability::kAv1);
        break;
      case MediaCapability::kVideo:
        // noop, as "video" is ignored by Chrome remoting.
        break;

      default:
        OSP_NOTREACHED();
    }
  }
  return out;
}

void MaybeSetDscp(const Offer& offer, const Answer& answer, Environment& env) {
  if (answer.send_indexes.empty() || answer.receiver_rtcp_dscp.empty()) {
    return;
  }

  // DSCP support is all or nothing, which is both recommended by the RFC
  // spec and also a practical result of sharing one UDP socket for audio
  // and video streams. Thus, only enable it if the receiver wanted it on
  // all selected streams.
  std::vector<int> sorted_indexes = answer.send_indexes;
  std::vector<int> sorted_dscp_indexes = answer.receiver_rtcp_dscp;
  std::ranges::sort(sorted_indexes);
  std::ranges::sort(sorted_dscp_indexes);
  if (sorted_indexes != sorted_dscp_indexes) {
    return;
  }

  // To be spec compliant, the DSCP value is nested on each stream. However,
  // we either use one DSCP value for every stream, or none at all. If dynamic
  // DSCP values end up being supported, we may need to look up the original
  // stream here.
  std::optional<int> suggested_dscp;
  if (!offer.audio_streams.empty()) {
    suggested_dscp = offer.audio_streams.front().stream.receiver_rtcp_dscp;
  } else if (!offer.video_streams.empty()) {
    suggested_dscp = offer.video_streams.front().stream.receiver_rtcp_dscp;
  }
  if (suggested_dscp) {
    env.SetDscp(static_cast<UdpSocket::DscpMode>(suggested_dscp.value()));
  }
}

}  // namespace

SenderSession::Client::~Client() = default;

SenderSession::SenderSession(Configuration config)
    : config_(config),
      messenger_(
          *config_.message_port,
          config_.message_source_id,
          config_.message_destination_id,
          [this](Error error) {
            OSP_DLOG_WARN << "SenderSession message port error: " << error;
            config_.client.OnError(this, error);
          },
          config_.environment->task_runner()),
      input_messenger_([this](std::vector<uint8_t> message) {
        const Error error = this->messenger_.SendInputMessage(message);
        if (!error.ok()) {
          OSP_LOG_WARN << "Failed to send INPUT message: " << error;
        }
      }),
      packet_router_(*config_.environment),
      inactivity_alarm_(config_.environment->now_function(),
                        config_.environment->task_runner()) {
  packet_router_.SetPacketActivityCallbacks(
      SenderPacketRouter::PacketActivityCallbacks{
          .on_outbound_packet_sent = [this] { OnOutboundPacketSent(); },
          .on_rtcp_received = [this] { OnRtcpPacketReceived(); },
          .on_all_senders_destroyed = [this] { DisarmInactivityTimer(); },
      });
  messenger_.SetHandler(ReceiverMessage::Type::kInput,
                        [this](ErrorOr<ReceiverMessage> message) {
                          this->OnInputMessage(std::move(message));
                        });

  if (config_.udp_receive_buffer_size.has_value()) {
    config_.environment->SetReceiveBufferSize(*config_.udp_receive_buffer_size);
  }
  OSP_CHECK_GT(config_.session_inactivity_timeout,
               std::chrono::milliseconds::zero());
  if (config_.udp_send_buffer_size.has_value()) {
    config_.environment->SetSendBufferSize(*config_.udp_send_buffer_size);
  }
}

SenderSession::~SenderSession() {
  DisarmInactivityTimer();
  config_.environment->SetStatisticsCollector(nullptr);
}

Error SenderSession::Negotiate(std::vector<AudioCaptureConfig> audio_configs,
                               std::vector<VideoCaptureConfig> video_configs) {
  // Negotiating with no streams doesn't make any sense.
  if (audio_configs.empty() && video_configs.empty()) {
    return Error(Error::Code::kParameterInvalid,
                 "Need at least one audio or video config to negotiate.");
  }
  if (!AreAllValid(audio_configs, video_configs)) {
    return Error(Error::Code::kParameterInvalid, "Invalid configs provided.");
  }

  const OfferOptions options{
      .use_android_rtp_hack = config_.use_android_rtp_hack,
      .enable_dscp = config_.enable_dscp,
      .supports_input_events = input_messenger_.receive_message_cb() != nullptr,
      .enable_data_channels = config_.create_web_transport_client != nullptr};
  Offer offer = CreateMirroringOffer(audio_configs, video_configs, options);
  return StartNegotiation(std::move(audio_configs), std::move(video_configs),
                          std::move(offer));
}

Error SenderSession::NegotiateRemoting(AudioCaptureConfig audio_config,
                                       VideoCaptureConfig video_config) {
  // Remoting requires both an audio and a video configuration.
  if (!IsValidAudioCaptureConfig(audio_config) ||
      !IsValidVideoCaptureConfig(video_config)) {
    return Error(Error::Code::kParameterInvalid,
                 "Passed invalid audio or video config.");
  }

  const OfferOptions options{
      .use_android_rtp_hack = config_.use_android_rtp_hack,
      .enable_dscp = config_.enable_dscp,
      .supports_input_events =
          input_messenger_.receive_message_cb() != nullptr};
  Offer offer = CreateRemotingOffer(audio_config, video_config, options);
  return StartNegotiation({audio_config}, {video_config}, std::move(offer));
}

Error SenderSession::RequestCapabilities() {
  return messenger_.SendRequest(
      SenderMessage{SenderMessage::Type::kGetCapabilities,
                    ++current_sequence_number_, true},
      ReceiverMessage::Type::kCapabilitiesResponse,
      [this](ErrorOr<ReceiverMessage> message) {
        OnCapabilitiesResponse(std::move(message));
      });
}

int SenderSession::GetEstimatedNetworkBandwidth() const {
  return packet_router_.ComputeNetworkBandwidth();
}

void SenderSession::SetStatsClient(SenderStatsClient* client) {
  OSP_CHECK(!stats_client_) << "Client should only be set once.";
  stats_client_ = client;

  // Create a StatisticsAnalyzer which can call the given stats_client_.
  stats_analyzer_ = std::make_unique<StatisticsAnalyzer>(
      stats_client_.get(), config_.environment->now_function(),
      config_.environment->task_runner(), ClockOffsetEstimator::Create());

  // Instantiating StatisticsAnalyzer will create a StatisticsCollector, which
  // should be set as the StatsCollector for the environment.
  config_.environment->SetStatisticsCollector(
      stats_analyzer_->statistics_collector());

  // Repeatedly takes and analyzes frame / packet events, and sends stats to
  // `stats_client_`.
  stats_analyzer_->ScheduleAnalysis();
}

void SenderSession::SetInputCallback(
    std::function<void(InputMessage)> callback) {
  if (callback) {
    input_messenger_.SetReceiveMessageCallback(
        [cb = std::move(callback)](std::unique_ptr<InputMessage> message) {
          cb(std::move(*message));
        });
  } else {
    input_messenger_.SetReceiveMessageCallback(nullptr);
  }
}

void SenderSession::SendInputMessage(const InputMessage& message) {
  if (state_ == State::kIdle) {
    OSP_DLOG_WARN << "Can't send an INPUT message without a currently "
                     "negotiated session.";
    return;
  }

  input_messenger_.SendMessageToRemote(message);
}

void SenderSession::ResetState() {
  DisarmInactivityTimer();
  state_ = State::kIdle;
  current_negotiation_.reset();
  SenderDataSession::Reset(data_session_);
}

Error SenderSession::StartNegotiation(
    std::vector<AudioCaptureConfig> audio_configs,
    std::vector<VideoCaptureConfig> video_configs,
    Offer offer) {
  // Any data session belongs to the previous negotiation. Streaming state is
  // left alone until the new ANSWER arrives.
  SenderDataSession::Reset(data_session_);
  const int sequence_number = ++current_sequence_number_;
  current_negotiation_ = std::unique_ptr<InProcessNegotiation>(
      new InProcessNegotiation{offer, std::move(audio_configs),
                               std::move(video_configs), sequence_number});

  return messenger_.SendRequest(
      SenderMessage{SenderMessage::Type::kOffer, sequence_number, true,
                    std::move(offer)},
      ReceiverMessage::Type::kAnswer,
      [this, sequence_number](ErrorOr<ReceiverMessage> message) {
        OnAnswer(sequence_number, std::move(message));
      });
}

void SenderSession::OnAnswer(int sequence_number,
                             ErrorOr<ReceiverMessage> message) {
  if (!current_negotiation_ ||
      current_negotiation_->sequence_number != sequence_number) {
    return;
  }
  if (!message) {
    ResetState();
    // Answer timeouts are reported separately since API consumers
    // may wish to track them in metrics.
    if (message.error().code() == Error::Code::kMessageTimeout) {
      config_.client.OnError(this, AnswerTimeoutError());
    } else {
      config_.client.OnError(this, message.error());
    }
    return;
  }

  if (!message.value().valid ||
      message.value().type != ReceiverMessage::Type::kAnswer) {
    ResetState();
    HandleErrorMessage(message.value(), InvalidAnswerError());
    return;
  }

  const Answer& answer = std::get<Answer>(message.value().body);
  ConfiguredSenders senders = SelectSenders(answer);
  // If we didn't select any senders, the negotiation was unsuccessful.
  if (!senders.audio_sender && !senders.video_sender) {
    ResetState();
    config_.client.OnError(this, Error(Error::Code::kNoStreamSelected,
                                       "Invalid answer response message"));
    return;
  }

  // Populate capture recommendations from the receiver's ANSWER for both
  // Mirroring and Remoting sessions so the client can respect the receiver's
  // display and codec constraints in either mode.
  const capture_recommendations::Recommendations recommendations =
      capture_recommendations::GetRecommendations(answer);
  if (current_negotiation_->offer.cast_mode == CastMode::kMirroring) {
    state_ = State::kStreaming;
  } else {
    state_ = State::kRemoting;
  }

  // Set up the data session before OnNegotiated(), so that a renegotiation
  // started from inside it drops this data session. The data session reports
  // to the client from separate tasks, never from inside this call.
  SenderDataSession::Reset(data_session_);
  InitializeDataSession(answer);

  config_.client.OnNegotiated(this, std::move(senders), recommendations);
}

void SenderSession::OnCapabilitiesResponse(ErrorOr<ReceiverMessage> message) {
  // Some receivers may not send a capabilities response at all, or may send an
  // error response to indicate remoting is not supported.
  if (!message) {
    config_.client.OnError(this, Error(Error::Code::kRemotingNotSupported,
                                       message.error().message()));
    return;
  }

  if (!message.value().valid ||
      message.value().type != ReceiverMessage::Type::kCapabilitiesResponse) {
    HandleErrorMessage(message.value(), InvalidCapabilitiesResponseError());
    return;
  }

  const ReceiverCapability& caps =
      std::get<ReceiverCapability>(message.value().body);
  int remoting_version = caps.remoting_version;
  // If not set, we assume it is version 1.
  if (remoting_version == ReceiverCapability::kRemotingVersionUnknown) {
    remoting_version = 1;
  }

  if (remoting_version > kSupportedRemotingVersion) {
    std::string error_message = std::format(
        "Receiver is using too new of a version for remoting ({} > {})",
        remoting_version, kSupportedRemotingVersion);
    config_.client.OnError(this, Error(Error::Code::kRemotingNotSupported,
                                       std::move(error_message)));
    return;
  }

  config_.client.OnCapabilitiesDetermined(this, ToCapabilities(caps));
}

void SenderSession::OnInputMessage(ErrorOr<ReceiverMessage> message) {
  if (!message) {
    config_.client.OnError(this, message.error());
    return;
  }

  if (!message.value().valid ||
      message.value().type != ReceiverMessage::Type::kInput) {
    HandleErrorMessage(message.value(), InvalidInputError());
    return;
  }

  const auto& body = std::get<std::vector<uint8_t>>(message.value().body);
  input_messenger_.ProcessMessageFromRemote(body);
}

void SenderSession::HandleErrorMessage(ReceiverMessage message,
                                       const Error& default_error) {
  OSP_CHECK(!message.valid);
  if (std::holds_alternative<ReceiverError>(message.body)) {
    const ReceiverError& error = std::get<ReceiverError>(message.body);
    Error converted_error = error.ToError();

    // Error ANSWER responses other than kNoStreamSelected (which callers use to
    // retry codec selection) are reported as default_error (kInvalidAnswer) so
    // callers can distinguish rejected offers from transport or session errors.
    if (converted_error.code() == Error::Code::kUnknownError ||
        (message.type == ReceiverMessage::Type::kAnswer &&
         converted_error.code() != Error::Code::kNoStreamSelected)) {
      converted_error = Error(default_error.code(), converted_error.message());
    }
    config_.client.OnError(this, converted_error);
  } else {
    config_.client.OnError(this, default_error);
  }
}

std::unique_ptr<Sender> SenderSession::CreateSender(Ssrc receiver_ssrc,
                                                    const Stream& stream,
                                                    RtpPayloadType type) {
  // Session config is currently only for mirroring.
  SessionConfig config{stream.ssrc,
                       receiver_ssrc,
                       stream.rtp_timebase,
                       stream.channels,
                       stream.target_delay,
                       stream.aes_key,
                       stream.aes_iv_mask,
                       /* is_pli_enabled*/ true,
                       ToStreamType(type, config_.use_android_rtp_hack)};
  OSP_DCHECK(config.IsValid());
  return std::make_unique<SenderImpl>(*config_.environment, packet_router_,
                                      std::move(config), type);
}

void SenderSession::SpawnAudioSender(ConfiguredSenders* senders,
                                     Ssrc receiver_ssrc,
                                     int send_index,
                                     int config_index) {
  const AudioCaptureConfig& config =
      current_negotiation_->audio_configs[config_index];
  const RtpPayloadType payload_type =
      GetPayloadType(config.codec, config_.use_android_rtp_hack);
  for (const AudioStream& stream : current_negotiation_->offer.audio_streams) {
    if (stream.stream.index == send_index) {
      senders->audio_sender =
          CreateSender(receiver_ssrc, stream.stream, payload_type);
      senders->audio_config = config;
      break;
    }
  }
}

void SenderSession::SpawnVideoSender(ConfiguredSenders* senders,
                                     Ssrc receiver_ssrc,
                                     int send_index,
                                     int config_index) {
  const VideoCaptureConfig& config =
      current_negotiation_->video_configs[config_index];
  const RtpPayloadType payload_type =
      GetPayloadType(config.codec, config_.use_android_rtp_hack);
  for (const VideoStream& stream : current_negotiation_->offer.video_streams) {
    if (stream.stream.index == send_index) {
      senders->video_sender =
          CreateSender(receiver_ssrc, stream.stream, payload_type);
      senders->video_config = config;
      break;
    }
  }
}

SenderSession::ConfiguredSenders SenderSession::SelectSenders(
    const Answer& answer) {
  OSP_CHECK(current_negotiation_);
  DisarmInactivityTimer();

  // Although we already have a message port set up with the TLS
  // address of the receiver, we don't know where to send the separate UDP
  // stream until we get the ANSWER message here.
  config_.environment->set_remote_endpoint(IPEndpoint{
      config_.remote_address, static_cast<uint16_t>(answer.udp_port)});
  OSP_LOG_INFO << "Streaming to " << config_.environment->remote_endpoint()
               << "...";

  // If DSCP was successfully negotiated, enable it.
  if (config_.enable_dscp) {
    MaybeSetDscp(current_negotiation_->offer, answer, *config_.environment);
  }

  ConfiguredSenders senders;
  for (size_t i = 0; i < answer.send_indexes.size(); ++i) {
    const Ssrc receiver_ssrc = answer.ssrcs[i];
    const size_t send_index = static_cast<size_t>(answer.send_indexes[i]);

    const auto audio_size = current_negotiation_->audio_configs.size();
    const auto video_size = current_negotiation_->video_configs.size();
    if (send_index < audio_size) {
      SpawnAudioSender(&senders, receiver_ssrc, send_index, send_index);
    } else if (send_index < (audio_size + video_size)) {
      SpawnVideoSender(&senders, receiver_ssrc, send_index,
                       send_index - audio_size);
    }
  }
  return senders;
}

void SenderSession::InitializeDataSession(const Answer& answer) {
  if (!config_.create_web_transport_client ||
      !answer.data_transport.has_value() ||
      answer.data_transport->protocol != DataTransportProtocol::kWebTransport) {
    return;
  }
  const int port = answer.data_transport->port;
  if (port <= 0 || port > std::numeric_limits<uint16_t>::max()) {
    OSP_LOG_WARN << "Ignoring data transport with invalid port: " << port;
    return;
  }
  OSP_VLOG << "Data transport offered on port " << port;
  TaskRunner& task_runner = config_.environment->task_runner();
  data_session_ = SenderDataSession::Create(
      *this, task_runner, config_.create_web_transport_client(task_runner),
      IPEndpoint{config_.remote_address, static_cast<uint16_t>(port)},
      answer.data_transport->certificate_fingerprint);
}

void SenderSession::OnDataSessionOpened(DataSessionBase* data_session) {
  // Called from its own task, and only for the current data session: Reset()
  // detaches any previous one.
  OSP_CHECK_EQ(data_session_.get(), data_session);
  config_.client.OnDataSessionOpened(this, *data_session_);
}

void SenderSession::OnDataSessionClosed(DataSessionBase* data_session,
                                        const Error& error) {
  OSP_CHECK_EQ(data_session_.get(), data_session);
  // Called from its own task, so the data session is not on the call stack.
  data_session_.reset();
  // The client may renegotiate or destroy this session from here.
  config_.client.OnDataSessionClosed(this, error);
}

void SenderSession::OnOutboundPacketSent() {
  if (state_ != State::kIdle && !is_inactivity_timer_armed_) {
    is_inactivity_timer_armed_ = true;
    inactivity_alarm_.ScheduleFromNow([this] { OnInactivityTimeout(); },
                                      config_.session_inactivity_timeout);
  }
}

void SenderSession::OnRtcpPacketReceived() {
  if (state_ != State::kIdle) {
    is_inactivity_timer_armed_ = true;
    inactivity_alarm_.ScheduleFromNow([this] { OnInactivityTimeout(); },
                                      config_.session_inactivity_timeout);
  }
}

void SenderSession::DisarmInactivityTimer() {
  is_inactivity_timer_armed_ = false;
  inactivity_alarm_.Cancel();
}

void SenderSession::OnInactivityTimeout() {
  OSP_LOG_WARN << "SenderSession timed out after "
               << config_.session_inactivity_timeout.count()
               << "ms without RTCP packets.";
  ResetState();
  config_.client.OnError(
      this,
      Error(Error::Code::kSessionInactivityTimeout,
            "No RTCP packets received before session inactivity timeout."));
}

}  // namespace openscreen::cast
