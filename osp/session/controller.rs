// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Sans-I/O OSP controller engine: optional authentication, session start,
//! playback control, and media frame queuing.

use std::collections::HashMap;

use osp_messages::{
    encode_framed_message, AgentInfo, AudioFrame, AuthStatusResult, DataFrame, MediaStreamOffer,
    MessageDemuxer, OspMessage, OspResult, RemotePlaybackControls, RemotePlaybackState,
    StreamingBufferStatus, StreamingCapabilities, StreamingSessionStartParams, VideoEncodingOffer,
    VideoFrame, VideoResolution,
};

use crate::auth::{ControllerAuthenticator, SessionKey};
use crate::types::{
    MediaStreamKind, OutboundMessage, ProtoError, QueuedDataFrame, SessionMode, StreamTarget,
};

#[derive(Debug, Clone, PartialEq)]
#[non_exhaustive]
pub enum ControllerEvent {
    ReceiverInfo(AgentInfo),
    Authenticated {
        session_key: SessionKey,
    },
    AuthenticationFailed,
    CapabilitiesReceived(StreamingCapabilities),
    PresentationStarted {
        connection_id: u64,
    },
    SessionStarted {
        mode: SessionMode,
        session_id: u64,
        remote_playback_id: Option<u64>,
    },
    RemoteStateUpdated(RemotePlaybackState),
    ReceiverStats {
        decoded_frames: u64,
        lost_frames: u64,
        buffer_status: StreamingBufferStatus,
        keyframe_needed: bool,
    },
    SessionTerminated,
}

#[derive(Debug, Clone, Default, PartialEq)]
#[must_use]
pub struct ControllerOutput {
    pub outbound_messages: Vec<OutboundMessage>,
    pub cancelled_frame_sequences: Vec<u64>,
    pub events: Vec<ControllerEvent>,
}

#[derive(Debug, Copy, Clone)]
struct InFlightMirroringFrame {
    deadline_us: u64,
    is_keyframe: bool,
}

#[must_use]
pub struct OspControllerEngine {
    demuxer: MessageDemuxer,
    authenticator: Option<Box<dyn ControllerAuthenticator>>,
    next_request_id: u64,
    authenticated: bool,
    mode: Option<SessionMode>,
    streaming_session_id: u64,
    remote_playback_id: u64,
    video_encoding_id: u64,
    audio_encoding_id: Option<u64>,
    data_encoding_id: Option<u64>,
    video_offered: bool,
    next_video_seq: u64,
    next_data_seq: u64,
    last_buffer_status: StreamingBufferStatus,
    in_flight_frames: HashMap<u64, InFlightMirroringFrame>,
}

impl Default for OspControllerEngine {
    fn default() -> Self {
        Self::new()
    }
}

impl OspControllerEngine {
    /// Creates a controller engine for a transport that has already
    /// authenticated the peer (for example a Cast Streaming data session whose
    /// WebTransport certificate fingerprint came from Cast OFFER and ANSWER).
    pub fn new() -> Self {
        Self::build(None, true)
    }

    /// Creates an unauthenticated controller engine that runs `authenticator`
    /// during [`Self::start_handshake`].
    pub fn with_authenticator(authenticator: Box<dyn ControllerAuthenticator>) -> Self {
        Self::build(Some(authenticator), false)
    }

    fn build(authenticator: Option<Box<dyn ControllerAuthenticator>>, authenticated: bool) -> Self {
        Self {
            demuxer: MessageDemuxer::new(),
            authenticator,
            next_request_id: 1,
            authenticated,
            mode: None,
            streaming_session_id: 0,
            remote_playback_id: 0,
            video_encoding_id: 200,
            audio_encoding_id: None,
            data_encoding_id: None,
            video_offered: false,
            next_video_seq: 0,
            next_data_seq: 0,
            last_buffer_status: StreamingBufferStatus::EnoughData,
            in_flight_frames: HashMap::new(),
        }
    }

    #[must_use]
    pub fn is_authenticated(&self) -> bool {
        self.authenticated
    }

    /// Returns the active Remoting epoch (`remote_playback_id`) when in
    /// `SessionMode::Remoting`.
    #[must_use]
    pub fn active_remote_playback_id(&self) -> Option<u64> {
        (self.mode == Some(SessionMode::Remoting)).then_some(self.remote_playback_id)
    }

    #[must_use]
    pub fn receiver_buffer_status(&self) -> StreamingBufferStatus {
        self.last_buffer_status
    }

    #[must_use]
    fn alloc_request_id(&mut self) -> u64 {
        let id = self.next_request_id;
        self.next_request_id += 1;
        id
    }

    /// Returns the opening messages: an `agent-info-request`, followed by the
    /// authenticator's opening handshake message when unauthenticated.
    pub fn start_handshake(&mut self) -> Result<Vec<OutboundMessage>, ProtoError> {
        let info_req = OspMessage::AgentInfoRequest { request_id: self.alloc_request_id() };
        let mut outbound = vec![OutboundMessage::control(encode_framed_message(&info_req)?)];
        if let Some(auth) = &mut self.authenticator {
            let init = auth.initial_message();
            outbound.push(OutboundMessage::control(encode_framed_message(&init)?));
        }
        Ok(outbound)
    }

    pub fn request_capabilities(&mut self) -> Result<OutboundMessage, ProtoError> {
        let msg = OspMessage::StreamingCapabilitiesRequest { request_id: self.alloc_request_id() };
        Ok(OutboundMessage::control(encode_framed_message(&msg)?))
    }

    pub fn start_presentation(
        &mut self,
        presentation_id: &str,
        url: &str,
    ) -> Result<OutboundMessage, ProtoError> {
        self.mode = Some(SessionMode::Presentation);
        let msg = OspMessage::PresentationStartRequest {
            request_id: self.alloc_request_id(),
            presentation_id: presentation_id.to_owned(),
            url: url.to_owned(),
        };
        Ok(OutboundMessage::control(encode_framed_message(&msg)?))
    }

    pub fn start_remoting_session(
        &mut self,
        codec_name: &str,
        width: u32,
        height: u32,
        time_scale: u64,
        extra_data: &[u8],
    ) -> Result<OutboundMessage, ProtoError> {
        let offer = MediaStreamOffer {
            media_stream_id: 1,
            display_name: Some("Open Screen Rust Remoting".to_owned()),
            audio: Vec::new(),
            video: vec![VideoEncodingOffer {
                encoding_id: self.video_encoding_id,
                codec_name: codec_name.to_owned(),
                time_scale,
                resolution: Some(VideoResolution {
                    width: u64::from(width),
                    height: u64::from(height),
                }),
                codec_config: if extra_data.is_empty() {
                    Vec::new()
                } else {
                    vec![extra_data.to_vec()]
                },
                ..Default::default()
            }],
            data: Vec::new(),
        };
        let controls = RemotePlaybackControls {
            paused: Some(false),
            volume: Some(1.0),
            playback_rate: Some(1.0),
            ..Default::default()
        };
        self.start_remoting_with_offer(offer, controls)
    }

    /// Starts buffered `RemotePlayback` remoting of any mix of audio, video,
    /// and data encodings described by `offer`, with `controls` as the initial
    /// playback state. Increments `remote_playback_id` to allocate a fresh
    /// playback epoch; subsequent `queue_*` calls target that epoch.
    pub fn start_remoting_with_offer(
        &mut self,
        offer: MediaStreamOffer,
        controls: RemotePlaybackControls,
    ) -> Result<OutboundMessage, ProtoError> {
        if offer.audio.is_empty() && offer.video.is_empty() && offer.data.is_empty() {
            return Err(ProtoError::InvalidSession);
        }
        self.mode = Some(SessionMode::Remoting);
        self.streaming_session_id += 1;
        self.remote_playback_id += 1;
        self.next_video_seq = 0;
        self.next_data_seq = 0;
        self.video_offered = !offer.video.is_empty();
        if let Some(v) = offer.video.first() {
            self.video_encoding_id = v.encoding_id;
        }
        self.audio_encoding_id = offer.audio.first().map(|a| a.encoding_id);
        self.data_encoding_id = offer.data.first().map(|d| d.encoding_id);
        let req = OspMessage::RemotePlaybackStartRequest {
            request_id: self.alloc_request_id(),
            remote_playback_id: self.remote_playback_id,
            sources: Vec::new(),
            controls: Some(controls),
            remoting: Some(StreamingSessionStartParams {
                streaming_session_id: self.streaming_session_id,
                stream_offers: vec![offer],
                desired_stats_interval_us: 250_000,
            }),
        };
        Ok(OutboundMessage::control(encode_framed_message(&req)?))
    }

    pub fn start_mirroring_session(
        &mut self,
        codec_name: &str,
        width: u32,
        height: u32,
        time_scale: u64,
        extra_data: &[u8],
    ) -> Result<OutboundMessage, ProtoError> {
        self.mode = Some(SessionMode::Mirroring);
        self.streaming_session_id += 1;
        self.video_offered = true;
        self.next_video_seq = 0;
        self.in_flight_frames.clear();
        let req = OspMessage::StreamingSessionStartRequest {
            request_id: self.alloc_request_id(),
            params: StreamingSessionStartParams {
                streaming_session_id: self.streaming_session_id,
                stream_offers: vec![MediaStreamOffer {
                    media_stream_id: 1,
                    display_name: Some("Open Screen Rust Low-Latency Mirroring".to_owned()),
                    audio: Vec::new(),
                    video: vec![VideoEncodingOffer {
                        encoding_id: self.video_encoding_id,
                        codec_name: codec_name.to_owned(),
                        time_scale,
                        resolution: Some(VideoResolution {
                            width: u64::from(width),
                            height: u64::from(height),
                        }),
                        codec_config: if extra_data.is_empty() {
                            Vec::new()
                        } else {
                            vec![extra_data.to_vec()]
                        },
                        ..Default::default()
                    }],
                    data: Vec::new(),
                }],
                desired_stats_interval_us: 100_000,
            },
        };
        Ok(OutboundMessage::control(encode_framed_message(&req)?))
    }

    pub fn modify_remote_playback(
        &mut self,
        controls: RemotePlaybackControls,
    ) -> Result<OutboundMessage, ProtoError> {
        if self.mode != Some(SessionMode::Remoting) {
            return Err(ProtoError::InvalidSession);
        }
        if controls.seek.is_some() || controls.fast_seek.is_some() {
            self.remote_playback_id += 1;
            self.next_video_seq = 0;
        }
        let msg = OspMessage::RemotePlaybackModifyRequest {
            request_id: self.alloc_request_id(),
            remote_playback_id: self.remote_playback_id,
            controls,
        };
        Ok(OutboundMessage::control(encode_framed_message(&msg)?))
    }

    pub fn queue_video_frame(
        &mut self,
        start_time_ticks: u64,
        duration_ticks: Option<u64>,
        is_keyframe: bool,
        payload: Vec<u8>,
        now_us: u64,
        mirroring_budget_us: u64,
    ) -> Result<ControllerOutput, ProtoError> {
        self.queue_video_frame_with_hdr_metadata(
            start_time_ticks,
            duration_ticks,
            is_keyframe,
            payload,
            None,
            now_us,
            mirroring_budget_us,
        )
    }

    /// Like `queue_video_frame`, but attaches ITU-T T.35 dynamic HDR metadata
    /// (for example HDR10+) to the frame.
    #[allow(clippy::too_many_arguments)]
    pub fn queue_video_frame_with_hdr_metadata(
        &mut self,
        start_time_ticks: u64,
        duration_ticks: Option<u64>,
        is_keyframe: bool,
        payload: Vec<u8>,
        hdr_dynamic_metadata: Option<Vec<u8>>,
        now_us: u64,
        mirroring_budget_us: u64,
    ) -> Result<ControllerOutput, ProtoError> {
        let Some(mode) = self.mode else {
            return Err(ProtoError::InvalidSession);
        };
        if !matches!(mode, SessionMode::Remoting | SessionMode::Mirroring) || !self.video_offered {
            return Err(ProtoError::InvalidSession);
        }
        let seq = self.next_video_seq;
        self.next_video_seq += 1;

        let mut cancelled = Vec::new();
        if mode == SessionMode::Mirroring && is_keyframe {
            self.in_flight_frames.retain(|&old_seq, info| {
                if info.is_keyframe {
                    true
                } else {
                    cancelled.push(old_seq);
                    false
                }
            });
        }

        let vf = OspMessage::VideoFrame(VideoFrame {
            encoding_id: self.video_encoding_id,
            sequence_number: seq,
            depends_on: if is_keyframe || seq == 0 { Vec::new() } else { vec![-1] },
            start_time: start_time_ticks,
            duration: duration_ticks,
            payload,
            video_rotation: None,
            hdr_dynamic_metadata,
        });
        let bytes = encode_framed_message(&vf)?;

        let target = if mode == SessionMode::Mirroring {
            let deadline_us = now_us.saturating_add(mirroring_budget_us);
            self.in_flight_frames.insert(seq, InFlightMirroringFrame { deadline_us, is_keyframe });
            StreamTarget::PerFrameUnidirectional { sequence_number: seq, is_keyframe, deadline_us }
        } else {
            StreamTarget::OrderedMediaStream {
                epoch_id: self.remote_playback_id,
                kind: MediaStreamKind::Video,
                encoding_id: self.video_encoding_id,
            }
        };

        Ok(ControllerOutput {
            outbound_messages: vec![OutboundMessage::new(target, bytes)],
            cancelled_frame_sequences: cancelled,
            events: Vec::new(),
        })
    }

    pub fn mark_frame_delivered(&mut self, sequence_number: u64) {
        self.in_flight_frames.remove(&sequence_number);
    }

    /// Queues an `audio-frame` for the audio encoding offered in
    /// `start_remoting_with_offer`.
    pub fn queue_audio_frame(
        &mut self,
        start_time_ticks: u64,
        duration_ticks: Option<u64>,
        payload: Vec<u8>,
    ) -> Result<OutboundMessage, ProtoError> {
        let (Some(SessionMode::Remoting), Some(encoding_id)) = (self.mode, self.audio_encoding_id)
        else {
            return Err(ProtoError::InvalidSession);
        };
        let af = OspMessage::AudioFrame(AudioFrame {
            encoding_id,
            start_time: start_time_ticks,
            payload,
            duration: duration_ticks,
        });
        Ok(OutboundMessage::new(
            StreamTarget::OrderedMediaStream {
                epoch_id: self.remote_playback_id,
                kind: MediaStreamKind::Audio,
                encoding_id,
            },
            encode_framed_message(&af)?,
        ))
    }

    /// Queues a `data-frame` (for example a still image) for the data encoding
    /// offered in `start_remoting_with_offer` and returns its sequence number,
    /// which `RemotePlaybackControls::presented_data_frame` can later refer to.
    pub fn queue_data_frame(
        &mut self,
        start_time_ticks: Option<u64>,
        payload: Vec<u8>,
        rotation: Option<u64>,
        is_prefetch: bool,
    ) -> Result<QueuedDataFrame, ProtoError> {
        let (Some(SessionMode::Remoting), Some(encoding_id)) = (self.mode, self.data_encoding_id)
        else {
            return Err(ProtoError::InvalidSession);
        };
        let seq = self.next_data_seq;
        self.next_data_seq += 1;
        let df = OspMessage::DataFrame(DataFrame {
            encoding_id,
            sequence_number: Some(seq),
            start_time: start_time_ticks,
            duration: None,
            payload,
            rotation,
        });
        let kind = if is_prefetch { MediaStreamKind::DataPrefetch } else { MediaStreamKind::Data };
        Ok(QueuedDataFrame {
            sequence_number: seq,
            message: OutboundMessage::new(
                StreamTarget::OrderedMediaStream {
                    epoch_id: self.remote_playback_id,
                    kind,
                    encoding_id,
                },
                encode_framed_message(&df)?,
            ),
        })
    }

    #[must_use]
    pub fn expire_overdue_frames(&mut self, now_us: u64) -> Vec<u64> {
        let mut expired = Vec::new();
        self.in_flight_frames.retain(|&seq, info| {
            if now_us >= info.deadline_us {
                expired.push(seq);
                false
            } else {
                true
            }
        });
        expired.sort_unstable();
        expired
    }

    pub fn terminate_session(&mut self) -> Result<OutboundMessage, ProtoError> {
        let Some(mode) = self.mode.take() else {
            return Err(ProtoError::InvalidSession);
        };
        let msg = match mode {
            SessionMode::Presentation => OspMessage::PresentationTerminationRequest {
                request_id: self.alloc_request_id(),
                presentation_id: "pres-1".to_owned(),
                reason: 2,
            },
            SessionMode::Remoting => OspMessage::RemotePlaybackTerminationRequest {
                request_id: self.alloc_request_id(),
                remote_playback_id: self.remote_playback_id,
                reason: 11,
            },
            SessionMode::Mirroring => OspMessage::StreamingSessionTerminateRequest {
                request_id: self.alloc_request_id(),
                streaming_session_id: self.streaming_session_id,
            },
        };
        Ok(OutboundMessage::control(encode_framed_message(&msg)?))
    }

    pub fn on_stream_data(
        &mut self,
        stream_id: u64,
        data: &[u8],
        fin: bool,
    ) -> Result<ControllerOutput, ProtoError> {
        let messages = self.demuxer.push_stream_data(stream_id, data, fin)?;
        let mut out = ControllerOutput::default();

        for msg in messages {
            match msg {
                OspMessage::AgentInfoResponse { agent_info, .. } => {
                    out.events.push(ControllerEvent::ReceiverInfo(agent_info));
                }
                OspMessage::AuthSpake2Handshake { psk_status, public_value, .. } => {
                    if let Some(auth) = &mut self.authenticator {
                        match auth.on_handshake(psk_status, &public_value) {
                            Ok(Some(reply)) => {
                                out.outbound_messages
                                    .push(OutboundMessage::control(encode_framed_message(&reply)?));
                            }
                            Ok(None) => {}
                            Err(_) => out.events.push(ControllerEvent::AuthenticationFailed),
                        }
                    }
                }
                OspMessage::AuthSpake2Confirmation { confirmation_value } => {
                    if let Some(auth) = &mut self.authenticator {
                        match auth.on_confirmation(&confirmation_value) {
                            Ok(session_key) => {
                                self.authenticated = true;
                                out.events.push(ControllerEvent::Authenticated { session_key });
                            }
                            Err(_) => out.events.push(ControllerEvent::AuthenticationFailed),
                        }
                    }
                }
                OspMessage::AuthStatus { result } => {
                    if self.authenticator.is_some() && result != AuthStatusResult::Authenticated {
                        out.events.push(ControllerEvent::AuthenticationFailed);
                    }
                }
                OspMessage::StreamingCapabilitiesResponse { capabilities, .. } => {
                    out.events.push(ControllerEvent::CapabilitiesReceived(capabilities));
                }
                OspMessage::PresentationStartResponse { result, connection_id, .. } => {
                    if result == OspResult::Success {
                        out.events.push(ControllerEvent::PresentationStarted { connection_id });
                    }
                }
                OspMessage::RemotePlaybackStartResponse { state, remoting, .. } => {
                    if remoting.as_ref().is_some_and(|r| r.result == OspResult::Success) {
                        out.events.push(ControllerEvent::SessionStarted {
                            mode: SessionMode::Remoting,
                            session_id: self.streaming_session_id,
                            remote_playback_id: Some(self.remote_playback_id),
                        });
                    }
                    if let Some(st) = state {
                        out.events.push(ControllerEvent::RemoteStateUpdated(st));
                    }
                }
                OspMessage::StreamingSessionStartResponse { params, .. } => {
                    if params.result == OspResult::Success {
                        out.events.push(ControllerEvent::SessionStarted {
                            mode: SessionMode::Mirroring,
                            session_id: self.streaming_session_id,
                            remote_playback_id: None,
                        });
                    }
                }
                OspMessage::RemotePlaybackModifyResponse { state: Some(st), .. }
                | OspMessage::RemotePlaybackStateEvent { state: st, .. } => {
                    out.events.push(ControllerEvent::RemoteStateUpdated(st));
                }
                OspMessage::StreamingSessionReceiverStatsEvent { mut video, .. } => {
                    if let Some(vstats) = video.pop() {
                        let status = vstats
                            .remote_buffer_status
                            .unwrap_or(StreamingBufferStatus::EnoughData);
                        self.last_buffer_status = status;
                        out.events.push(ControllerEvent::ReceiverStats {
                            decoded_frames: vstats.cumulative_decoded_frames.unwrap_or(0),
                            lost_frames: vstats.cumulative_lost_frames.unwrap_or(0),
                            buffer_status: status,
                            keyframe_needed: vstats.keyframe_needed.unwrap_or(false),
                        });
                    }
                }
                OspMessage::PresentationTerminationResponse { .. }
                | OspMessage::RemotePlaybackTerminationResponse { .. }
                | OspMessage::StreamingSessionTerminateResponse { .. } => {
                    out.events.push(ControllerEvent::SessionTerminated);
                }
                _ => {}
            }
        }
        Ok(out)
    }
}
