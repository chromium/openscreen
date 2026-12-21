// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Tests for the sans-I/O controller and receiver engines.

use std::error::Error;

use crate::streaming_messages::{hdr10_color, hdr_capabilities, hdr_remoting_offer};
use osp::messages::{
    decode_framed_message, encode_framed_message, AuthSpake2PskStatus, AuthStatusResult,
    BitstreamFormat, ChangedTextTrack, ConnectionMessage, MediaErrorCode, MediaStreamOffer,
    MediaTimelineRange, OspMessage, OspResult, ReceiverStatsVideo, RemotePlaybackControls,
    RemotePlaybackState, StreamingBufferStatus, StreamingSessionStartParams,
    StreamingSessionStartResponseParams, TextTrackCue, TextTrackMode, UrlAvailability,
    VideoEncodingOffer, VideoFrame, VideoResolution,
};
use osp::session::{
    ControllerAuthenticator, ControllerEvent, MediaStreamKind, OspControllerEngine,
    OspReceiverConfig, OspReceiverEngine, ProtoError, QueuedDataFrame, ReceiverAuthenticator,
    ReceiverEvent, SessionKey, SessionMode, StreamTarget,
};

fn hdr_receiver_config() -> OspReceiverConfig {
    OspReceiverConfig {
        capabilities: Some(hdr_capabilities()),
        max_stream_buffer_bytes: 64 * 1024 * 1024,
        ..Default::default()
    }
}
use rust_gtest_interop::prelude::*;

struct FakeControllerAuth {
    token: String,
    fail_confirmation: bool,
}

impl ControllerAuthenticator for FakeControllerAuth {
    fn initial_message(&mut self) -> OspMessage {
        OspMessage::AuthSpake2Handshake {
            initiation_token: Some(self.token.clone()),
            psk_status: AuthSpake2PskStatus::PskInput,
            public_value: vec![1, 2, 3],
        }
    }

    fn on_handshake(
        &mut self,
        _psk_status: AuthSpake2PskStatus,
        public_value: &[u8],
    ) -> Result<Option<OspMessage>, ProtoError> {
        if public_value != [4, 5, 6] {
            return Err(ProtoError::AuthenticationFailed);
        }
        Ok(Some(OspMessage::AuthSpake2Confirmation {
            confirmation_value: if self.fail_confirmation { vec![9] } else { vec![7, 8] },
        }))
    }

    fn on_confirmation(&mut self, confirmation_value: &[u8]) -> Result<SessionKey, ProtoError> {
        if confirmation_value == [10, 11] {
            Ok(SessionKey::new([0x42; 32]))
        } else {
            Err(ProtoError::AuthenticationFailed)
        }
    }
}

struct FakeReceiverAuth {
    expected_token: String,
}

impl ReceiverAuthenticator for FakeReceiverAuth {
    fn on_handshake(
        &mut self,
        initiation_token: Option<&str>,
        public_value: &[u8],
    ) -> Result<OspMessage, AuthStatusResult> {
        if initiation_token != Some(self.expected_token.as_str()) {
            return Err(AuthStatusResult::SecretUnknown);
        }
        if public_value != [1, 2, 3] {
            return Err(AuthStatusResult::ProofInvalid);
        }
        Ok(OspMessage::AuthSpake2Handshake {
            initiation_token: Some(self.expected_token.clone()),
            psk_status: AuthSpake2PskStatus::PskShown,
            public_value: vec![4, 5, 6],
        })
    }

    fn on_confirmation(
        &mut self,
        confirmation_value: &[u8],
    ) -> Result<(OspMessage, SessionKey), AuthStatusResult> {
        if confirmation_value == [7, 8] {
            Ok((
                OspMessage::AuthSpake2Confirmation { confirmation_value: vec![10, 11] },
                SessionKey::new([0x42; 32]),
            ))
        } else {
            Err(AuthStatusResult::ProofInvalid)
        }
    }
}

fn pump_handshake(ctrl: &mut OspControllerEngine, rx: &mut OspReceiverEngine) {
    let mut to_rx = ctrl.start_handshake().unwrap();
    while !to_rx.is_empty() {
        let mut to_ctrl = Vec::new();
        for msg in to_rx {
            to_ctrl.extend(rx.on_stream_data(2, &msg.bytes, false).unwrap().outbound_messages);
        }
        let mut next_to_rx = Vec::new();
        for msg in to_ctrl {
            next_to_rx.extend(ctrl.on_stream_data(3, &msg.bytes, false).unwrap().outbound_messages);
        }
        to_rx = next_to_rx;
    }
}

#[gtest(OspTest, PluggableAuthenticatorHandshake)]
fn test_pluggable_authenticator_handshake() {
    let mut ctrl = OspControllerEngine::with_authenticator(Box::new(FakeControllerAuth {
        token: "tok-1".to_owned(),
        fail_confirmation: false,
    }));
    let mut rx = OspReceiverEngine::with_authenticator(
        OspReceiverConfig::default(),
        Box::new(FakeReceiverAuth { expected_token: "tok-1".to_owned() }),
    );
    expect_false!(ctrl.is_authenticated());
    expect_false!(rx.is_authenticated());

    pump_handshake(&mut ctrl, &mut rx);
    expect_true!(ctrl.is_authenticated());
    expect_true!(rx.is_authenticated());

    // Wrong initiation token fails mutual authentication.
    let mut bad_ctrl = OspControllerEngine::with_authenticator(Box::new(FakeControllerAuth {
        token: "wrong".to_owned(),
        fail_confirmation: false,
    }));
    let mut rx2 = OspReceiverEngine::with_authenticator(
        OspReceiverConfig::default(),
        Box::new(FakeReceiverAuth { expected_token: "tok-1".to_owned() }),
    );
    let init = bad_ctrl.start_handshake().unwrap();
    let mut auth_failed = false;
    for msg in init {
        let rx_out = rx2.on_stream_data(2, &msg.bytes, false).unwrap();
        for ev in rx_out.events {
            if matches!(ev, ReceiverEvent::AuthenticationFailed) {
                auth_failed = true;
            }
        }
        for reply in rx_out.outbound_messages {
            let ctrl_out = bad_ctrl.on_stream_data(3, &reply.bytes, false).unwrap();
            for ev in ctrl_out.events {
                if matches!(ev, ControllerEvent::AuthenticationFailed) {
                    auth_failed = true;
                }
            }
        }
    }
    expect_true!(auth_failed);
    expect_false!(rx2.is_authenticated());
}

#[gtest(OspTest, PreAuthenticatedIgnoresSpake2Revocation)]
fn test_pre_authenticated_ignores_spake2() {
    let mut ctrl = OspControllerEngine::new();
    let mut rx = OspReceiverEngine::new(OspReceiverConfig::default());
    let fake_spake = encode_framed_message(&OspMessage::AuthSpake2Handshake {
        initiation_token: Some("bogus".to_owned()),
        psk_status: AuthSpake2PskStatus::PskInput,
        public_value: vec![0; 16],
    })
    .unwrap();
    let out = rx.on_stream_data(2, &fake_spake, false).unwrap();
    expect_true!(rx.is_authenticated());
    expect_eq!(out.outbound_messages.len(), 1);
    let (msg, _) = decode_framed_message(&out.outbound_messages[0].bytes).unwrap();
    expect_eq!(msg, OspMessage::AuthStatus { result: AuthStatusResult::Authenticated });

    let fake_status =
        encode_framed_message(&OspMessage::AuthStatus { result: AuthStatusResult::ProofInvalid })
            .unwrap();
    let ctrl_out = ctrl.on_stream_data(3, &fake_status, false).unwrap();
    expect_true!(ctrl.is_authenticated());
    expect_true!(ctrl_out.events.is_empty());
}

#[gtest(OspTest, CapabilitiesAndPresentationLifecycle)]
fn test_capabilities_and_presentation_lifecycle() {
    let mut ctrl = OspControllerEngine::new();
    let mut rx = OspReceiverEngine::new(OspReceiverConfig::default());
    expect_true!(ctrl.is_authenticated());
    expect_true!(rx.is_authenticated());
    pump_handshake(&mut ctrl, &mut rx);

    let caps_req = ctrl.request_capabilities().unwrap();
    let caps_resp =
        rx.on_stream_data(2, &caps_req.bytes, false).unwrap().outbound_messages.remove(0);
    let ctrl_ev = ctrl.on_stream_data(3, &caps_resp.bytes, false).unwrap().events;
    expect_true!(matches!(ctrl_ev.as_slice(), [ControllerEvent::CapabilitiesReceived(_)]));

    let url_req = encode_framed_message(&OspMessage::PresentationUrlAvailabilityRequest {
        request_id: 77,
        urls: vec!["https://example.com".to_owned(), "ftp://bad".to_owned()],
        watch_duration_us: 10,
        watch_id: 1,
    })
    .unwrap();
    let url_resp = rx.on_stream_data(2, &url_req, false).unwrap().outbound_messages.remove(0);
    let (decoded, _) = decode_framed_message(&url_resp.bytes).unwrap();
    expect_eq!(
        decoded,
        OspMessage::PresentationUrlAvailabilityResponse {
            request_id: 77,
            availabilities: vec![UrlAvailability::Available, UrlAvailability::Invalid],
        }
    );

    let start = ctrl.start_presentation("pres-1", "https://example.com").unwrap();
    let rx_start = rx.on_stream_data(2, &start.bytes, false).unwrap();
    expect_true!(matches!(
        rx_start.events.as_slice(),
        [ReceiverEvent::PresentationStarted { connection_id: 1, .. }]
    ));
    let ctrl_start = ctrl.on_stream_data(3, &rx_start.outbound_messages[0].bytes, false).unwrap();
    expect_true!(matches!(
        ctrl_start.events.as_slice(),
        [ControllerEvent::PresentationStarted { connection_id: 1 }]
    ));

    let msg_bytes = encode_framed_message(&OspMessage::PresentationConnectionMessage {
        connection_id: 1,
        message: ConnectionMessage::Text("hi".to_owned()),
    })
    .unwrap();
    let msg_out = rx.on_stream_data(9, &msg_bytes, true).unwrap();
    expect_eq!(msg_out.events.len(), 2);
    expect_true!(matches!(msg_out.events[1], ReceiverEvent::StreamEnded { stream_id: 9 }));

    let term = ctrl.terminate_session().unwrap();
    let rx_term = rx.on_stream_data(2, &term.bytes, false).unwrap();
    let ctrl_term = ctrl.on_stream_data(3, &rx_term.outbound_messages[0].bytes, false).unwrap();
    expect_true!(matches!(ctrl_term.events.as_slice(), [ControllerEvent::SessionTerminated]));
}

#[gtest(OspTest, ControllerRemotingOfferQueueAndEpochs)]
fn test_controller_remoting_offer_queue_and_epochs() {
    let mut ctrl = OspControllerEngine::new();
    let start = ctrl
        .start_remoting_with_offer(
            hdr_remoting_offer(),
            RemotePlaybackControls { paused: Some(false), ..Default::default() },
        )
        .unwrap();
    expect_eq!(start.target, StreamTarget::ControlStream);
    expect_eq!(ctrl.active_remote_playback_id(), Some(1));

    let v0 = ctrl
        .queue_video_frame_with_hdr_metadata(0, Some(3_000), true, vec![0x65], Some(vec![9]), 0, 0)
        .unwrap();
    expect_eq!(
        v0.outbound_messages[0].target,
        StreamTarget::OrderedMediaStream {
            epoch_id: 1,
            kind: MediaStreamKind::Video,
            encoding_id: 20,
        }
    );

    let a0 = ctrl.queue_audio_frame(0, Some(960), vec![0x11]).unwrap();
    expect_eq!(
        a0.target,
        StreamTarget::OrderedMediaStream {
            epoch_id: 1,
            kind: MediaStreamKind::Audio,
            encoding_id: 10,
        }
    );

    let d_active = ctrl.queue_data_frame(Some(1_000), vec![1], Some(90), false).unwrap();
    expect_eq!(d_active.sequence_number, 0);
    expect_eq!(
        d_active.message.target,
        StreamTarget::OrderedMediaStream {
            epoch_id: 1,
            kind: MediaStreamKind::Data,
            encoding_id: 30,
        }
    );
    let d_prefetch = ctrl.queue_data_frame(None, vec![2], None, true).unwrap();
    expect_eq!(d_prefetch.sequence_number, 1);
    expect_eq!(
        d_prefetch.message.target,
        StreamTarget::OrderedMediaStream {
            epoch_id: 1,
            kind: MediaStreamKind::DataPrefetch,
            encoding_id: 30,
        }
    );

    // Pause keeps epoch 1; seek bumps epoch to 2.
    let _pause = ctrl
        .modify_remote_playback(RemotePlaybackControls { paused: Some(true), ..Default::default() })
        .unwrap();
    expect_eq!(ctrl.active_remote_playback_id(), Some(1));
    let _seek = ctrl
        .modify_remote_playback(RemotePlaybackControls { seek: Some(12.5), ..Default::default() })
        .unwrap();
    expect_eq!(ctrl.active_remote_playback_id(), Some(2));

    let start_resp = encode_framed_message(&OspMessage::RemotePlaybackStartResponse {
        request_id: 1,
        state: Some(RemotePlaybackState { position: Some(12.5), ..Default::default() }),
        remoting: Some(StreamingSessionStartResponseParams {
            result: OspResult::Success,
            stream_requests: Vec::new(),
            desired_stats_interval_us: 250_000,
        }),
    })
    .unwrap();
    let start_ev = ctrl.on_stream_data(3, &start_resp, false).unwrap().events;
    expect_eq!(start_ev.len(), 2);
    expect_true!(matches!(
        start_ev[0],
        ControllerEvent::SessionStarted {
            mode: SessionMode::Remoting,
            session_id: 1,
            remote_playback_id: Some(2),
        }
    ));

    let stats = encode_framed_message(&OspMessage::StreamingSessionReceiverStatsEvent {
        streaming_session_id: 1,
        system_time_us: 500,
        audio: Vec::new(),
        video: vec![ReceiverStatsVideo {
            encoding_id: 20,
            cumulative_decoded_frames: Some(42),
            cumulative_lost_frames: Some(1),
            remote_buffer_status: Some(StreamingBufferStatus::TooMuchData),
            keyframe_needed: Some(true),
            ..Default::default()
        }],
    })
    .unwrap();
    let stats_ev = ctrl.on_stream_data(3, &stats, false).unwrap().events;
    expect_eq!(ctrl.receiver_buffer_status(), StreamingBufferStatus::TooMuchData);
    expect_true!(matches!(
        stats_ev.as_slice(),
        [ControllerEvent::ReceiverStats {
            decoded_frames: 42,
            lost_frames: 1,
            buffer_status: StreamingBufferStatus::TooMuchData,
            keyframe_needed: true,
        }]
    ));

    let term = ctrl.terminate_session().unwrap();
    let (decoded_term, _) = decode_framed_message(&term.bytes).unwrap();
    expect_true!(matches!(
        decoded_term,
        OspMessage::RemotePlaybackTerminationRequest { remote_playback_id: 2, .. }
    ));
}

#[gtest(OspTest, SansIoRemotingEndToEnd)]
fn test_sans_io_remoting_end_to_end() {
    let mut ctrl = OspControllerEngine::new();
    let mut rx = OspReceiverEngine::new(OspReceiverConfig::default());
    pump_handshake(&mut ctrl, &mut rx);

    let rem_start = ctrl
        .start_remoting_session("avc1.42C01F", 1920, 1080, 90_000, &[0, 0, 0, 1, 0x67])
        .unwrap();
    expect_eq!(ctrl.active_remote_playback_id(), Some(1));
    let rx_start = rx.on_stream_data(2, &rem_start.bytes, false).unwrap();
    expect_eq!(rx_start.events.len(), 1);

    let f0 = ctrl.queue_video_frame(0, Some(3_000), true, vec![0x65, 1], 1_000, 0).unwrap();
    expect_eq!(
        f0.outbound_messages[0].target,
        StreamTarget::OrderedMediaStream {
            epoch_id: 1,
            kind: MediaStreamKind::Video,
            encoding_id: 200,
        }
    );
    let rx_f0 = rx.on_stream_data(6, &f0.outbound_messages[0].bytes, false).unwrap();
    expect_eq!(rx_f0.events.len(), 1);

    let mod_msg = ctrl
        .modify_remote_playback(RemotePlaybackControls {
            paused: Some(true),
            seek: Some(30.0),
            changed_text_tracks: vec![ChangedTextTrack {
                id: "en".to_owned(),
                mode: TextTrackMode::Showing,
                added_cues: vec![TextTrackCue {
                    id: "c1".to_owned(),
                    range: MediaTimelineRange { start: 30.0, end: 35.0 },
                    text: "Hello Open Screen!".to_owned(),
                }],
                removed_cue_ids: Vec::new(),
            }],
            ..Default::default()
        })
        .unwrap();
    expect_eq!(ctrl.active_remote_playback_id(), Some(2));
    let rx_mod = rx.on_stream_data(2, &mod_msg.bytes, false).unwrap();
    if let ReceiverEvent::ControlsUpdated(upd) = &rx_mod.events[0] {
        expect_eq!(upd.epoch_id, 2);
        expect_eq!(upd.paused, Some(true));
        expect_eq!(upd.seek_seconds, Some(30.0));
        expect_eq!(upd.added_cues.len(), 1);
    } else {
        panic!("expected ControlsUpdated");
    }

    let telem = rx.build_periodic_telemetry(50_000, 30, 1, 30.0).unwrap();
    let mut saw_too_much = false;
    for msg in telem {
        for ev in ctrl.on_stream_data(3, &msg.bytes, false).unwrap().events {
            if matches!(
                ev,
                ControllerEvent::ReceiverStats {
                    buffer_status: StreamingBufferStatus::TooMuchData,
                    ..
                }
            ) {
                saw_too_much = true;
            }
        }
    }
    expect_true!(saw_too_much);
}

#[gtest(OspTest, SansIoMultiTrackHdrRemotingWithStillImages)]
fn test_sans_io_multi_track_hdr_remoting() {
    let mut ctrl = OspControllerEngine::new();
    let mut rx = OspReceiverEngine::new(hdr_receiver_config());

    let caps_req = ctrl.request_capabilities().unwrap();
    let mut saw_display = false;
    for msg in rx.on_stream_data(2, &caps_req.bytes, false).unwrap().outbound_messages {
        for ev in ctrl.on_stream_data(3, &msg.bytes, false).unwrap().events {
            if let ControllerEvent::CapabilitiesReceived(caps) = ev {
                saw_display = caps.display.is_some_and(|d| d.hdr_formats.len() == 1);
            }
        }
    }
    expect_true!(saw_display);

    let start = ctrl
        .start_remoting_with_offer(
            hdr_remoting_offer(),
            RemotePlaybackControls { force_sdr: Some(false), ..Default::default() },
        )
        .unwrap();
    let rx_start = rx.on_stream_data(2, &start.bytes, false).unwrap();
    match &rx_start.events[..] {
        [ReceiverEvent::SessionStarted {
            mode: SessionMode::Remoting,
            remote_playback_id: Some(1),
            video_config: Some(video),
            audio_config: Some(audio),
            data_config: Some(data),
            initial_controls: Some(controls),
            ..
        }] => {
            expect_eq!(video.encoding_id, 20);
            expect_eq!(video.width, 3840);
            expect_eq!(video.codec_config.len(), 2);
            expect_eq!(video.bitstream_format, Some(BitstreamFormat::AnnexB));
            expect_eq!(video.color, Some(hdr10_color()));
            expect_eq!(audio.channel_count, Some(2));
            expect_eq!(data.data_type_name, "image/jpeg-r");
            expect_eq!(controls.force_sdr, Some(false));
            expect_eq!(controls.epoch_id, 1);
        }
        other => panic!("unexpected start events: {other:?}"),
    }
    let mut started = false;
    for msg in rx_start.outbound_messages {
        for ev in ctrl.on_stream_data(3, &msg.bytes, false).unwrap().events {
            started |= matches!(
                ev,
                ControllerEvent::SessionStarted {
                    mode: SessionMode::Remoting,
                    remote_playback_id: Some(1),
                    ..
                }
            );
        }
    }
    expect_true!(started);

    let image = vec![0xff; 5 * 1024 * 1024];
    let QueuedDataFrame { sequence_number: seq, message: data_msg } =
        ctrl.queue_data_frame(None, image.clone(), Some(90), true).unwrap();
    expect_eq!(seq, 0);
    let mut data_events = Vec::new();
    let chunks: Vec<&[u8]> = data_msg.bytes.chunks(64 * 1024).collect();
    for (idx, chunk) in chunks.iter().enumerate() {
        let fin = idx + 1 == chunks.len();
        data_events.extend(rx.on_stream_data(10, chunk, fin).unwrap().events);
    }
    match &data_events[..] {
        [ReceiverEvent::DataFrameReady {
            encoding_id: 30,
            sequence_number: Some(0),
            rotation: Some(90),
            payload,
            ..
        }, ReceiverEvent::StreamEnded { stream_id: 10 }] => {
            expect_eq!(payload.len(), image.len());
        }
        other => panic!("unexpected data events: {} events", other.len()),
    }

    let audio_msg = ctrl.queue_audio_frame(0, Some(1_024), vec![0x21]).unwrap();
    expect_eq!(
        rx.on_stream_data(12, &audio_msg.bytes, false).unwrap().events,
        vec![ReceiverEvent::AudioFrameReady { pts_us: 0, payload: vec![0x21] }]
    );

    let hdr10_plus = vec![0xb5, 0x00, 0x3c, 0x00, 0x01, 0x04];
    let vf = ctrl
        .queue_video_frame_with_hdr_metadata(
            0,
            Some(1_500),
            true,
            vec![0, 0, 0, 1, 0x26],
            Some(hdr10_plus.clone()),
            0,
            0,
        )
        .unwrap();
    match &rx.on_stream_data(11, &vf.outbound_messages[0].bytes, false).unwrap().events[..] {
        [ReceiverEvent::VideoFrameReady { hdr_dynamic_metadata, .. }] => {
            expect_eq!(hdr_dynamic_metadata.as_ref(), Some(&hdr10_plus));
        }
        other => panic!("unexpected video events: {other:?}"),
    }

    let err_msg = rx.report_media_error(MediaErrorCode::DecodeError, "no HDR decoder").unwrap();
    let mut saw_error = false;
    for ev in ctrl.on_stream_data(3, &err_msg.bytes, false).unwrap().events {
        if let ControllerEvent::RemoteStateUpdated(st) = ev {
            saw_error = st.error.is_some_and(|e| e.code == MediaErrorCode::DecodeError);
        }
    }
    expect_true!(saw_error);
}

#[gtest(OspTest, EpochBumpingAndStaleMessageSuppression)]
fn test_epoch_bumping_and_stale_messages() {
    let mut ctrl = OspControllerEngine::new();
    let mut rx = OspReceiverEngine::new(OspReceiverConfig::default());

    let start1 = ctrl.start_remoting_session("avc1.42C01F", 1280, 720, 90_000, &[]).unwrap();
    expect_eq!(rx.on_stream_data(2, &start1.bytes, false).unwrap().events.len(), 1);

    let pause1 = ctrl
        .modify_remote_playback(RemotePlaybackControls { paused: Some(true), ..Default::default() })
        .unwrap();
    expect_eq!(ctrl.active_remote_playback_id(), Some(1));
    expect_eq!(rx.on_stream_data(2, &pause1.bytes, false).unwrap().events.len(), 1);

    let seek2 = ctrl
        .modify_remote_playback(RemotePlaybackControls { seek: Some(15.0), ..Default::default() })
        .unwrap();
    expect_eq!(ctrl.active_remote_playback_id(), Some(2));
    expect_eq!(rx.on_stream_data(2, &seek2.bytes, false).unwrap().events.len(), 1);

    let stale_mod = encode_framed_message(&OspMessage::RemotePlaybackModifyRequest {
        request_id: 90,
        remote_playback_id: 1,
        controls: RemotePlaybackControls { paused: Some(false), ..Default::default() },
    })
    .unwrap();
    let stale_out = rx.on_stream_data(2, &stale_mod, false).unwrap();
    expect_true!(stale_out.events.is_empty());
    expect_eq!(stale_out.outbound_messages.len(), 1);

    let start3 = ctrl
        .start_remoting_with_offer(
            MediaStreamOffer {
                media_stream_id: 1,
                video: vec![VideoEncodingOffer {
                    encoding_id: 201,
                    codec_name: "avc1.42C01F".to_owned(),
                    time_scale: 90_000,
                    resolution: Some(VideoResolution { width: 1920, height: 1080 }),
                    ..Default::default()
                }],
                ..Default::default()
            },
            RemotePlaybackControls::default(),
        )
        .unwrap();
    expect_eq!(ctrl.active_remote_playback_id(), Some(3));
    expect_eq!(rx.on_stream_data(2, &start3.bytes, false).unwrap().events.len(), 1);

    let stale_term = encode_framed_message(&OspMessage::RemotePlaybackTerminationRequest {
        request_id: 91,
        remote_playback_id: 1,
        reason: 11,
    })
    .unwrap();
    expect_true!(rx.on_stream_data(2, &stale_term, false).unwrap().events.is_empty());

    let stale_frame = encode_framed_message(&OspMessage::VideoFrame(VideoFrame {
        encoding_id: 200,
        sequence_number: 0,
        depends_on: Vec::new(),
        start_time: 0,
        duration: None,
        payload: vec![0x65],
        video_rotation: None,
        hdr_dynamic_metadata: None,
    }))
    .unwrap();
    expect_true!(rx.on_stream_data(6, &stale_frame, false).unwrap().events.is_empty());
}

#[gtest(OspTest, ReceiverRejectsUnsupportedCodecs)]
fn test_receiver_rejects_unsupported_codecs() {
    let mut ctrl = OspControllerEngine::new();
    let mut rx = OspReceiverEngine::new(hdr_receiver_config());

    let offer = MediaStreamOffer {
        media_stream_id: 1,
        video: vec![VideoEncodingOffer {
            encoding_id: 1,
            codec_name: "vp09.02.10.10".to_owned(),
            time_scale: 90_000,
            ..Default::default()
        }],
        ..Default::default()
    };
    let start = ctrl.start_remoting_with_offer(offer, RemotePlaybackControls::default()).unwrap();
    let rx_out = rx.on_stream_data(2, &start.bytes, false).unwrap();
    expect_true!(rx_out.events.is_empty());
    for msg in rx_out.outbound_messages {
        match decode_framed_message(&msg.bytes).unwrap().0 {
            OspMessage::RemotePlaybackStartResponse { remoting: Some(params), .. } => {
                expect_eq!(params.result, OspResult::PermanentError);
            }
            other => panic!("unexpected response: {other:?}"),
        }
        expect_true!(ctrl.on_stream_data(3, &msg.bytes, false).unwrap().events.is_empty());
    }
}

#[gtest(OspTest, MirroringPerFrameStreamsAndDeadlineExpiry)]
fn test_mirroring_per_frame_streams_and_deadline_expiry() {
    let mut ctrl = OspControllerEngine::new();
    let mut rx = OspReceiverEngine::new(OspReceiverConfig::default());

    let mir_start = ctrl.start_mirroring_session("avc1.640028", 1280, 720, 90_000, &[]).unwrap();
    expect_eq!(ctrl.active_remote_playback_id(), None);
    let rx_mir = rx.on_stream_data(2, &mir_start.bytes, false).unwrap();
    if let ReceiverEvent::SessionStarted { mode, .. } = &rx_mir.events[0] {
        expect_eq!(*mode, SessionMode::Mirroring);
    } else {
        panic!("expected Mirroring SessionStarted");
    }
    let ctrl_started =
        ctrl.on_stream_data(3, &rx_mir.outbound_messages[0].bytes, false).unwrap().events;
    expect_true!(matches!(
        ctrl_started.as_slice(),
        [ControllerEvent::SessionStarted { mode: SessionMode::Mirroring, .. }]
    ));

    let m0 = ctrl.queue_video_frame(0, Some(1_500), true, vec![0x65], 10_000, 16_667).unwrap();
    expect_eq!(
        m0.outbound_messages[0].target,
        StreamTarget::PerFrameUnidirectional {
            sequence_number: 0,
            is_keyframe: true,
            deadline_us: 26_667,
        }
    );
    expect_eq!(rx.on_stream_data(4, &m0.outbound_messages[0].bytes, true).unwrap().events.len(), 2);
    ctrl.mark_frame_delivered(0);

    let _m1 =
        ctrl.queue_video_frame(1_500, Some(1_500), false, vec![0x41], 20_000, 16_667).unwrap();
    let m2 = ctrl.queue_video_frame(3_000, Some(1_500), true, vec![0x65], 25_000, 16_667).unwrap();
    expect_eq!(m2.cancelled_frame_sequences, vec![1]);

    // Missing reference frame resets stream and triggers PLI telemetry.
    rx.on_stream_reset(5);
    let _p_missing =
        ctrl.queue_video_frame(4_500, Some(1_500), false, vec![0x41], 30_000, 16_667).unwrap();
    expect_eq!(ctrl.expire_overdue_frames(50_000), vec![2, 3]);

    let dropped_delta = OspMessage::VideoFrame(VideoFrame {
        encoding_id: 200,
        sequence_number: 99,
        depends_on: vec![-1],
        start_time: 6_000,
        duration: None,
        payload: vec![0x41],
        video_rotation: None,
        hdr_dynamic_metadata: None,
    });
    expect_true!(rx
        .on_stream_data(8, &encode_framed_message(&dropped_delta).unwrap(), false)
        .unwrap()
        .events
        .is_empty());
    let telem = rx.build_periodic_telemetry(60_000, 1, 1, 0.0).unwrap();
    let ctrl_telem = ctrl.on_stream_data(3, &telem[0].bytes, false).unwrap().events;
    expect_true!(matches!(
        ctrl_telem.as_slice(),
        [ControllerEvent::ReceiverStats { lost_frames: 2, keyframe_needed: true, .. }]
    ));

    let term = ctrl.terminate_session().unwrap();
    let rx_term = rx.on_stream_data(2, &term.bytes, false).unwrap();
    let ctrl_term = ctrl.on_stream_data(3, &rx_term.outbound_messages[0].bytes, false).unwrap();
    expect_true!(matches!(ctrl_term.events.as_slice(), [ControllerEvent::SessionTerminated]));
}

#[gtest(OspTest, ReceiverHandlesDependsOnOverflowAndDimensionClamping)]
fn test_receiver_handles_depends_on_overflow_and_dimension_clamping() {
    let cbor_err = ProtoError::from(osp::cbor::CborError::Malformed);
    expect_true!(!cbor_err.to_string().is_empty());
    expect_true!(cbor_err.source().is_some());

    let mut rx = OspReceiverEngine::new(OspReceiverConfig::default());
    let oversized_start = OspMessage::StreamingSessionStartRequest {
        request_id: 99,
        params: StreamingSessionStartParams {
            streaming_session_id: 1,
            stream_offers: vec![MediaStreamOffer {
                media_stream_id: 1,
                video: vec![VideoEncodingOffer {
                    encoding_id: 7,
                    codec_name: "avc1.640028".to_owned(),
                    time_scale: 90_000,
                    resolution: Some(VideoResolution {
                        width: u64::from(u32::MAX) + 10,
                        height: u64::from(u32::MAX) + 20,
                    }),
                    ..Default::default()
                }],
                ..Default::default()
            }],
            desired_stats_interval_us: 100_000,
        },
    };
    let rx_start =
        rx.on_stream_data(2, &encode_framed_message(&oversized_start).unwrap(), false).unwrap();
    match &rx_start.events[..] {
        [ReceiverEvent::SessionStarted { video_config: Some(cfg), .. }] => {
            expect_eq!(cfg.width, u32::MAX);
            expect_eq!(cfg.height, u32::MAX);
        }
        other => panic!("expected SessionStarted, got {other:?}"),
    }

    for (seq, dep) in [(1_u64, -5_i64), (u64::MAX, 1_i64)] {
        let frame = OspMessage::VideoFrame(VideoFrame {
            encoding_id: 7,
            sequence_number: seq,
            depends_on: vec![dep],
            start_time: 0,
            duration: None,
            payload: vec![0x41],
            video_rotation: None,
            hdr_dynamic_metadata: None,
        });
        let out = rx.on_stream_data(5, &encode_framed_message(&frame).unwrap(), false).unwrap();
        expect_true!(out.events.is_empty());
    }
}
