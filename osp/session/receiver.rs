// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Sans-I/O OSP receiver engine: optional authentication, capability
//! advertisement, offer negotiation, and media frame delivery.

use std::collections::HashSet;

use osp_messages::{
    encode_framed_message, AgentCapabilities, AgentInfo, AudioEncodingOffer, AuthStatusResult,
    ConnectionMessage, DataEncodingOffer, MediaError, MediaErrorCode, MediaTimelineRange,
    MessageDemuxer, OspMessage, OspResult, ReceiverStatsVideo, RemotePlaybackControls,
    RemotePlaybackState, StreamingBufferStatus, StreamingSessionStartResponseParams, TextTrackMode,
    UrlAvailability, VideoResolution,
};

use crate::auth::{ReceiverAuthenticator, SessionKey};
use crate::negotiation::{
    build_capabilities, negotiate_offers, NegotiatedStreams, NegotiatedVideoConfig,
    OspReceiverConfig,
};
use crate::types::{OutboundMessage, ProtoError, SessionMode};

#[derive(Debug, Clone, PartialEq)]
pub struct ActiveCaptionCue {
    pub id: String,
    pub start_sec: f64,
    pub end_sec: f64,
    pub text: String,
}

#[derive(Debug, Clone, PartialEq)]
pub struct PlaybackControlUpdate {
    pub epoch_id: u64,
    pub paused: Option<bool>,
    pub muted: Option<bool>,
    pub volume: Option<f64>,
    pub seek_seconds: Option<f64>,
    pub playback_rate: Option<f64>,
    pub added_cues: Vec<ActiveCaptionCue>,
    pub presented_data_frame: Option<u64>,
    pub force_sdr: Option<bool>,
    pub target_buffer_us: Option<u64>,
}

impl PlaybackControlUpdate {
    fn from_controls(epoch_id: u64, controls: &RemotePlaybackControls) -> Self {
        let mut added_cues = Vec::new();
        for track in &controls.changed_text_tracks {
            if track.mode == TextTrackMode::Showing {
                for cue in &track.added_cues {
                    added_cues.push(ActiveCaptionCue {
                        id: cue.id.clone(),
                        start_sec: cue.range.start,
                        end_sec: cue.range.end,
                        text: cue.text.clone(),
                    });
                }
            }
        }
        Self {
            epoch_id,
            paused: controls.paused,
            muted: controls.muted,
            volume: controls.volume,
            seek_seconds: controls.seek.or(controls.fast_seek),
            playback_rate: controls.playback_rate,
            added_cues,
            presented_data_frame: controls.presented_data_frame,
            force_sdr: controls.force_sdr,
            target_buffer_us: controls.target_buffer_us,
        }
    }
}

#[derive(Debug, Clone, PartialEq)]
#[non_exhaustive]
pub enum ReceiverEvent {
    Authenticated {
        session_key: SessionKey,
    },
    AuthenticationFailed,
    PresentationStarted {
        presentation_id: String,
        url: String,
        connection_id: u64,
    },
    PresentationMessage {
        connection_id: u64,
        message: ConnectionMessage,
    },
    SessionStarted {
        mode: SessionMode,
        session_id: u64,
        remote_playback_id: Option<u64>,
        video_config: Option<Box<NegotiatedVideoConfig>>,
        audio_config: Option<Box<AudioEncodingOffer>>,
        data_config: Option<Box<DataEncodingOffer>>,
        /// Initial controls sent with a `RemotePlayback` start request.
        initial_controls: Option<Box<PlaybackControlUpdate>>,
    },
    VideoFrameReady {
        sequence_number: u64,
        pts_us: u64,
        is_keyframe: bool,
        payload: Vec<u8>,
        /// ITU-T T.35 dynamic HDR metadata (for example HDR10+) to attach to
        /// this frame when decoding.
        hdr_dynamic_metadata: Option<Vec<u8>>,
    },
    AudioFrameReady {
        pts_us: u64,
        payload: Vec<u8>,
    },
    DataFrameReady {
        encoding_id: u64,
        sequence_number: Option<u64>,
        pts_us: Option<u64>,
        rotation: Option<u64>,
        payload: Vec<u8>,
    },
    StreamEnded {
        stream_id: u64,
    },
    ControlsUpdated(PlaybackControlUpdate),
    SessionTerminated {
        session_id: u64,
    },
}

#[derive(Debug, Clone, Default, PartialEq)]
#[must_use]
pub struct ReceiverOutput {
    pub outbound_messages: Vec<OutboundMessage>,
    pub events: Vec<ReceiverEvent>,
}

struct ActiveReceiverSession {
    mode: SessionMode,
    streaming_session_id: u64,
    remote_playback_id: Option<u64>,
    audio_encoding_id: Option<u64>,
    video_encoding_id: Option<u64>,
    data_encoding_id: Option<u64>,
    video_time_scale: u64,
    audio_time_scale: u64,
    data_time_scale: u64,
    decoded_video_frames: u64,
    lost_video_frames: u64,
    received_seqs: HashSet<u64>,
    keyframe_needed: bool,
    paused: bool,
    muted: bool,
    volume: f64,
    playback_rate: f64,
    position_sec: f64,
    duration_sec: Option<f64>,
    resolution: Option<VideoResolution>,
    error: Option<MediaError>,
}

impl ActiveReceiverSession {
    fn new(
        mode: SessionMode,
        streaming_session_id: u64,
        remote_playback_id: Option<u64>,
        negotiated: &NegotiatedStreams,
    ) -> Self {
        Self {
            mode,
            streaming_session_id,
            remote_playback_id,
            audio_encoding_id: negotiated.audio.as_ref().map(|a| a.encoding_id),
            video_encoding_id: negotiated.video.as_ref().map(|v| v.encoding_id),
            data_encoding_id: negotiated.data.as_ref().map(|d| d.encoding_id),
            video_time_scale: negotiated.video.as_ref().map_or(90_000, |v| v.time_scale),
            audio_time_scale: negotiated.audio.as_ref().map_or(48_000, |a| a.time_scale.max(1)),
            data_time_scale: negotiated.data.as_ref().map_or(1_000_000, |d| d.time_scale.max(1)),
            decoded_video_frames: 0,
            lost_video_frames: 0,
            received_seqs: HashSet::new(),
            keyframe_needed: false,
            paused: false,
            muted: false,
            volume: 1.0,
            playback_rate: 1.0,
            position_sec: 0.0,
            duration_sec: None,
            resolution: negotiated.video.as_ref().map(|v| VideoResolution {
                width: u64::from(v.width),
                height: u64::from(v.height),
            }),
            error: None,
        }
    }
}

#[must_use]
fn ticks_to_us(ticks: u64, time_scale: u64) -> u64 {
    let us = u128::from(ticks) * 1_000_000 / u128::from(time_scale.max(1));
    u64::try_from(us).unwrap_or(u64::MAX)
}

#[must_use]
pub struct OspReceiverEngine {
    cfg: OspReceiverConfig,
    demuxer: MessageDemuxer,
    authenticator: Option<Box<dyn ReceiverAuthenticator>>,
    authenticated: bool,
    next_connection_id: u64,
    active_session: Option<ActiveReceiverSession>,
}

impl OspReceiverEngine {
    /// Creates a receiver engine for a transport that has already authenticated
    /// the peer (for example a Cast Streaming data session whose WebTransport
    /// certificate fingerprint came from Cast OFFER and ANSWER).
    pub fn new(cfg: OspReceiverConfig) -> Self {
        Self::build(cfg, None, true)
    }

    /// Creates an unauthenticated receiver engine that verifies incoming peers
    /// with `authenticator`.
    pub fn with_authenticator(
        cfg: OspReceiverConfig,
        authenticator: Box<dyn ReceiverAuthenticator>,
    ) -> Self {
        Self::build(cfg, Some(authenticator), false)
    }

    fn build(
        cfg: OspReceiverConfig,
        authenticator: Option<Box<dyn ReceiverAuthenticator>>,
        authenticated: bool,
    ) -> Self {
        let demuxer = MessageDemuxer::with_max_buffer_bytes(cfg.max_stream_buffer_bytes);
        Self {
            cfg,
            demuxer,
            authenticator,
            authenticated,
            next_connection_id: 1,
            active_session: None,
        }
    }

    #[must_use]
    pub fn is_authenticated(&self) -> bool {
        self.authenticated
    }

    pub fn on_stream_data(
        &mut self,
        stream_id: u64,
        data: &[u8],
        fin: bool,
    ) -> Result<ReceiverOutput, ProtoError> {
        let messages = self.demuxer.push_stream_data(stream_id, data, fin)?;
        let mut out = ReceiverOutput::default();
        for msg in messages {
            self.handle_message(msg, &mut out)?;
        }
        if fin {
            out.events.push(ReceiverEvent::StreamEnded { stream_id });
        }
        Ok(out)
    }

    pub fn on_stream_reset(&mut self, stream_id: u64) {
        self.demuxer.reset_stream(stream_id);
        if let Some(sess) = &mut self.active_session
            && sess.mode == SessionMode::Mirroring
        {
            sess.lost_video_frames += 1;
        }
    }

    pub fn build_periodic_telemetry(
        &mut self,
        now_us: u64,
        queued_frames: usize,
        decoded_frames_delta: u64,
        current_position_sec: f64,
    ) -> Result<Vec<OutboundMessage>, ProtoError> {
        let Some(sess) = &mut self.active_session else {
            return Ok(Vec::new());
        };
        sess.decoded_video_frames += decoded_frames_delta;
        sess.position_sec = current_position_sec;

        let buffer_status = if queued_frames == 0 {
            StreamingBufferStatus::InsufficientData
        } else if queued_frames > 24 {
            StreamingBufferStatus::TooMuchData
        } else {
            StreamingBufferStatus::EnoughData
        };

        let mut messages = Vec::with_capacity(2);
        if let Some(vid_id) = sess.video_encoding_id {
            let queued_u64 = u64::try_from(queued_frames).unwrap_or(u64::MAX);
            let stats = OspMessage::StreamingSessionReceiverStatsEvent {
                streaming_session_id: sess.streaming_session_id,
                system_time_us: now_us,
                audio: Vec::new(),
                video: vec![ReceiverStatsVideo {
                    encoding_id: vid_id,
                    cumulative_decoded_frames: Some(sess.decoded_video_frames),
                    cumulative_lost_frames: Some(sess.lost_video_frames),
                    cumulative_buffer_delay_us: Some(queued_u64.saturating_mul(16_666)),
                    cumulative_decode_delay_us: Some(3_500),
                    remote_buffer_status: Some(buffer_status),
                    keyframe_needed: Some(sess.keyframe_needed),
                    target_playout_delay_us: Some(if sess.mode == SessionMode::Mirroring {
                        50_000
                    } else {
                        200_000
                    }),
                }],
            };
            messages.push(OutboundMessage::control(encode_framed_message(&stats)?));
        }
        if let Some(rp_id) = sess.remote_playback_id {
            let state_ev = OspMessage::RemotePlaybackStateEvent {
                remote_playback_id: rp_id,
                state: Self::snapshot_remote_state(sess, queued_frames),
            };
            messages.push(OutboundMessage::control(encode_framed_message(&state_ev)?));
        }
        Ok(messages)
    }

    /// Records a playback failure for the active `RemotePlayback` session and
    /// returns a `remote-playback-state-event` reporting it to the controller.
    pub fn report_media_error(
        &mut self,
        code: MediaErrorCode,
        message: &str,
    ) -> Result<OutboundMessage, ProtoError> {
        let Some(sess) = &mut self.active_session else {
            return Err(ProtoError::InvalidSession);
        };
        let Some(rp_id) = sess.remote_playback_id else {
            return Err(ProtoError::InvalidSession);
        };
        sess.error = Some(MediaError { code, message: message.to_owned() });
        let state_ev = OspMessage::RemotePlaybackStateEvent {
            remote_playback_id: rp_id,
            state: Self::snapshot_remote_state(sess, 0),
        };
        Ok(OutboundMessage::control(encode_framed_message(&state_ev)?))
    }

    #[must_use]
    fn snapshot_remote_state(
        sess: &ActiveReceiverSession,
        queued_frames: usize,
    ) -> RemotePlaybackState {
        let queued_f64 = f64::from(u32::try_from(queued_frames).unwrap_or(u32::MAX));
        let buffered_end = sess.position_sec + queued_f64 / 30.0;
        RemotePlaybackState {
            error: sess.error.clone(),
            duration: sess.duration_sec,
            buffered_time_ranges: vec![MediaTimelineRange {
                start: sess.position_sec,
                end: buffered_end,
            }],
            position: Some(sess.position_sec),
            playback_rate: Some(sess.playback_rate),
            paused: Some(sess.paused),
            seeking: Some(false),
            stalled: Some(false),
            ended: Some(false),
            volume: Some(sess.volume),
            muted: Some(sess.muted),
            resolution: sess.resolution,
        }
    }

    fn push_control(out: &mut ReceiverOutput, msg: &OspMessage) -> Result<(), ProtoError> {
        let bytes = encode_framed_message(msg)?;
        out.outbound_messages.push(OutboundMessage::control(bytes));
        Ok(())
    }

    fn handle_message(
        &mut self,
        msg: OspMessage,
        out: &mut ReceiverOutput,
    ) -> Result<(), ProtoError> {
        match msg {
            OspMessage::AgentInfoRequest { request_id } => {
                let resp = OspMessage::AgentInfoResponse {
                    request_id,
                    agent_info: AgentInfo {
                        display_name: self.cfg.display_name.clone(),
                        model_name: self.cfg.model_name.clone(),
                        capabilities: AgentCapabilities::RECEIVE_AUDIO
                            | AgentCapabilities::RECEIVE_VIDEO
                            | AgentCapabilities::RECEIVE_PRESENTATION
                            | AgentCapabilities::RECEIVE_REMOTE_PLAYBACK
                            | AgentCapabilities::RECEIVE_STREAMING,
                        state_token: "ready-v1".to_owned(),
                        locales: vec!["en-US".to_owned()],
                    },
                };
                Self::push_control(out, &resp)?;
            }
            OspMessage::AuthSpake2Handshake { .. } | OspMessage::AuthSpake2Confirmation { .. }
                if self.authenticator.is_none() =>
            {
                // The transport already authenticated the controller, so a
                // SPAKE2 exchange can neither grant nor revoke trust.
                Self::push_control(
                    out,
                    &OspMessage::AuthStatus { result: AuthStatusResult::Authenticated },
                )?;
            }
            OspMessage::AuthSpake2Handshake { initiation_token, public_value, .. } => {
                let Some(auth) = &mut self.authenticator else {
                    return Err(ProtoError::AuthenticationFailed);
                };
                match auth.on_handshake(initiation_token.as_deref(), &public_value) {
                    Ok(reply) => Self::push_control(out, &reply)?,
                    Err(result) => {
                        Self::push_control(out, &OspMessage::AuthStatus { result })?;
                        out.events.push(ReceiverEvent::AuthenticationFailed);
                    }
                }
            }
            OspMessage::AuthSpake2Confirmation { confirmation_value } => {
                let Some(auth) = &mut self.authenticator else {
                    return Err(ProtoError::AuthenticationFailed);
                };
                match auth.on_confirmation(&confirmation_value) {
                    Ok((reply, session_key)) => {
                        self.authenticated = true;
                        Self::push_control(out, &reply)?;
                        Self::push_control(
                            out,
                            &OspMessage::AuthStatus { result: AuthStatusResult::Authenticated },
                        )?;
                        out.events.push(ReceiverEvent::Authenticated { session_key });
                    }
                    Err(result) => {
                        self.authenticated = false;
                        Self::push_control(out, &OspMessage::AuthStatus { result })?;
                        out.events.push(ReceiverEvent::AuthenticationFailed);
                    }
                }
            }
            OspMessage::PresentationUrlAvailabilityRequest { request_id, urls, .. } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                let availabilities = urls
                    .iter()
                    .map(|u| {
                        if u.starts_with("https://") || u.starts_with("http://") {
                            UrlAvailability::Available
                        } else {
                            UrlAvailability::Invalid
                        }
                    })
                    .collect();
                Self::push_control(
                    out,
                    &OspMessage::PresentationUrlAvailabilityResponse { request_id, availabilities },
                )?;
            }
            OspMessage::PresentationStartRequest { request_id, presentation_id, url } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                let conn_id = self.next_connection_id;
                self.next_connection_id += 1;
                Self::push_control(
                    out,
                    &OspMessage::PresentationStartResponse {
                        request_id,
                        result: OspResult::Success,
                        connection_id: conn_id,
                    },
                )?;
                out.events.push(ReceiverEvent::PresentationStarted {
                    presentation_id,
                    url,
                    connection_id: conn_id,
                });
            }
            OspMessage::PresentationConnectionMessage { connection_id, message } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                out.events.push(ReceiverEvent::PresentationMessage { connection_id, message });
            }
            OspMessage::PresentationTerminationRequest { request_id, .. } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                Self::push_control(
                    out,
                    &OspMessage::PresentationTerminationResponse {
                        request_id,
                        result: OspResult::Success,
                    },
                )?;
                out.events.push(ReceiverEvent::SessionTerminated { session_id: 0 });
            }
            OspMessage::StreamingCapabilitiesRequest { request_id } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                Self::push_control(
                    out,
                    &OspMessage::StreamingCapabilitiesResponse {
                        request_id,
                        capabilities: build_capabilities(&self.cfg),
                    },
                )?;
            }
            OspMessage::RemotePlaybackStartRequest {
                request_id,
                remote_playback_id,
                sources: _,
                controls,
                remoting,
            } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                let Some(remoting_offer) = remoting else {
                    Self::push_control(
                        out,
                        &OspMessage::RemotePlaybackStartResponse {
                            request_id,
                            state: None,
                            remoting: None,
                        },
                    )?;
                    return Ok(());
                };
                let negotiated = negotiate_offers(&self.cfg, &remoting_offer.stream_offers);
                if negotiated.requests.is_empty() {
                    Self::push_control(
                        out,
                        &OspMessage::RemotePlaybackStartResponse {
                            request_id,
                            state: None,
                            remoting: Some(StreamingSessionStartResponseParams {
                                result: OspResult::PermanentError,
                                stream_requests: Vec::new(),
                                desired_stats_interval_us: remoting_offer.desired_stats_interval_us,
                            }),
                        },
                    )?;
                    return Ok(());
                }
                let mut sess = ActiveReceiverSession::new(
                    SessionMode::Remoting,
                    remoting_offer.streaming_session_id,
                    Some(remote_playback_id),
                    &negotiated,
                );
                if let Some(c) = &controls {
                    sess.paused = c.paused.unwrap_or(false);
                    sess.muted = c.muted.unwrap_or(false);
                    sess.volume = c.volume.unwrap_or(1.0);
                    sess.playback_rate = c.playback_rate.unwrap_or(1.0);
                    if let Some(seek) = c.seek.or(c.fast_seek) {
                        sess.position_sec = seek;
                    }
                }
                let state = Self::snapshot_remote_state(&sess, 0);
                self.active_session = Some(sess);

                Self::push_control(
                    out,
                    &OspMessage::RemotePlaybackStartResponse {
                        request_id,
                        state: Some(state),
                        remoting: Some(StreamingSessionStartResponseParams {
                            result: OspResult::Success,
                            stream_requests: negotiated.requests,
                            desired_stats_interval_us: remoting_offer.desired_stats_interval_us,
                        }),
                    },
                )?;
                out.events.push(ReceiverEvent::SessionStarted {
                    mode: SessionMode::Remoting,
                    session_id: remoting_offer.streaming_session_id,
                    remote_playback_id: Some(remote_playback_id),
                    video_config: negotiated.video.map(Box::new),
                    audio_config: negotiated.audio.map(Box::new),
                    data_config: negotiated.data.map(Box::new),
                    initial_controls: controls.as_ref().map(|c| {
                        Box::new(PlaybackControlUpdate::from_controls(remote_playback_id, c))
                    }),
                });
            }
            OspMessage::StreamingSessionStartRequest { request_id, params } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                let negotiated = negotiate_offers(&self.cfg, &params.stream_offers);
                let result = if negotiated.requests.is_empty() {
                    OspResult::PermanentError
                } else {
                    self.active_session = Some(ActiveReceiverSession::new(
                        SessionMode::Mirroring,
                        params.streaming_session_id,
                        None,
                        &negotiated,
                    ));
                    OspResult::Success
                };
                Self::push_control(
                    out,
                    &OspMessage::StreamingSessionStartResponse {
                        request_id,
                        params: StreamingSessionStartResponseParams {
                            result,
                            stream_requests: negotiated.requests,
                            desired_stats_interval_us: params.desired_stats_interval_us,
                        },
                    },
                )?;
                if result == OspResult::Success {
                    out.events.push(ReceiverEvent::SessionStarted {
                        mode: SessionMode::Mirroring,
                        session_id: params.streaming_session_id,
                        remote_playback_id: None,
                        video_config: negotiated.video.map(Box::new),
                        audio_config: negotiated.audio.map(Box::new),
                        data_config: negotiated.data.map(Box::new),
                        initial_controls: None,
                    });
                }
            }
            OspMessage::RemotePlaybackModifyRequest {
                request_id,
                remote_playback_id,
                controls,
            } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                let Some(sess) = &mut self.active_session else {
                    Self::push_control(
                        out,
                        &OspMessage::RemotePlaybackModifyResponse {
                            request_id,
                            result: OspResult::InvalidPresentationId,
                            state: None,
                        },
                    )?;
                    return Ok(());
                };
                let Some(active_rp_id) = sess.remote_playback_id else {
                    Self::push_control(
                        out,
                        &OspMessage::RemotePlaybackModifyResponse {
                            request_id,
                            result: OspResult::InvalidPresentationId,
                            state: None,
                        },
                    )?;
                    return Ok(());
                };
                if remote_playback_id < active_rp_id {
                    Self::push_control(
                        out,
                        &OspMessage::RemotePlaybackModifyResponse {
                            request_id,
                            result: OspResult::TransientError,
                            state: None,
                        },
                    )?;
                    return Ok(());
                }
                if remote_playback_id > active_rp_id {
                    if controls.seek.is_some() || controls.fast_seek.is_some() {
                        sess.remote_playback_id = Some(remote_playback_id);
                        sess.received_seqs.clear();
                    } else {
                        Self::push_control(
                            out,
                            &OspMessage::RemotePlaybackModifyResponse {
                                request_id,
                                result: OspResult::TransientError,
                                state: None,
                            },
                        )?;
                        return Ok(());
                    }
                }
                if let Some(p) = controls.paused {
                    sess.paused = p;
                }
                if let Some(m) = controls.muted {
                    sess.muted = m;
                }
                if let Some(v) = controls.volume {
                    sess.volume = v;
                }
                if let Some(r) = controls.playback_rate {
                    sess.playback_rate = r;
                }
                let update = PlaybackControlUpdate::from_controls(remote_playback_id, &controls);
                if let Some(seek_sec) = update.seek_seconds {
                    sess.position_sec = seek_sec;
                    sess.received_seqs.clear();
                }

                let state = Self::snapshot_remote_state(sess, 0);
                Self::push_control(
                    out,
                    &OspMessage::RemotePlaybackModifyResponse {
                        request_id,
                        result: OspResult::Success,
                        state: Some(state),
                    },
                )?;
                out.events.push(ReceiverEvent::ControlsUpdated(update));
            }
            OspMessage::VideoFrame(vf) => {
                let Some(sess) = &mut self.active_session else {
                    return Err(ProtoError::InvalidSession);
                };
                if sess.video_encoding_id != Some(vf.encoding_id) {
                    return Ok(());
                }
                let is_keyframe = vf.depends_on.is_empty();
                let deps_satisfied = is_keyframe
                    || vf.depends_on.iter().all(|&rel| {
                        vf.sequence_number
                            .checked_add_signed(rel)
                            .is_some_and(|ref_seq| sess.received_seqs.contains(&ref_seq))
                    });
                if sess.mode == SessionMode::Mirroring && !deps_satisfied {
                    sess.lost_video_frames += 1;
                    sess.keyframe_needed = true;
                    return Ok(());
                }
                if is_keyframe {
                    sess.keyframe_needed = false;
                }
                sess.received_seqs.insert(vf.sequence_number);

                out.events.push(ReceiverEvent::VideoFrameReady {
                    sequence_number: vf.sequence_number,
                    pts_us: ticks_to_us(vf.start_time, sess.video_time_scale),
                    is_keyframe,
                    payload: vf.payload,
                    hdr_dynamic_metadata: vf.hdr_dynamic_metadata,
                });
            }
            OspMessage::AudioFrame(af) => {
                let Some(sess) = &self.active_session else {
                    return Err(ProtoError::InvalidSession);
                };
                if sess.audio_encoding_id != Some(af.encoding_id) {
                    return Ok(());
                }
                out.events.push(ReceiverEvent::AudioFrameReady {
                    pts_us: ticks_to_us(af.start_time, sess.audio_time_scale),
                    payload: af.payload,
                });
            }
            OspMessage::DataFrame(df) => {
                let Some(sess) = &self.active_session else {
                    return Err(ProtoError::InvalidSession);
                };
                if sess.data_encoding_id != Some(df.encoding_id) {
                    return Ok(());
                }
                out.events.push(ReceiverEvent::DataFrameReady {
                    encoding_id: df.encoding_id,
                    sequence_number: df.sequence_number,
                    pts_us: df.start_time.map(|t| ticks_to_us(t, sess.data_time_scale)),
                    rotation: df.rotation,
                    payload: df.payload,
                });
            }
            OspMessage::RemotePlaybackTerminationRequest {
                request_id, remote_playback_id, ..
            } => {
                if let Some(sess) = &self.active_session
                    && let Some(active_rp_id) = sess.remote_playback_id
                    && active_rp_id > remote_playback_id
                {
                    Self::push_control(
                        out,
                        &OspMessage::RemotePlaybackTerminationResponse {
                            request_id,
                            result: OspResult::Success,
                        },
                    )?;
                    return Ok(());
                }
                let sess_id = self.active_session.take().map_or(0, |s| s.streaming_session_id);
                Self::push_control(
                    out,
                    &OspMessage::RemotePlaybackTerminationResponse {
                        request_id,
                        result: OspResult::Success,
                    },
                )?;
                out.events.push(ReceiverEvent::SessionTerminated { session_id: sess_id });
            }
            OspMessage::StreamingSessionTerminateRequest { request_id, streaming_session_id } => {
                self.active_session = None;
                Self::push_control(
                    out,
                    &OspMessage::StreamingSessionTerminateResponse { request_id },
                )?;
                out.events
                    .push(ReceiverEvent::SessionTerminated { session_id: streaming_session_id });
            }
            _ => {}
        }
        Ok(())
    }
}
