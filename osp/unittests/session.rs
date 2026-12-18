// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Tests for the sans-I/O controller and receiver engines.

use crate::streaming_messages::hdr_remoting_offer;
use osp::messages::{
    decode_framed_message, encode_framed_message, AuthSpake2PskStatus, AuthStatusResult,
    ConnectionMessage, OspMessage, OspResult, ReceiverStatsVideo, RemotePlaybackControls,
    RemotePlaybackState, StreamingBufferStatus, StreamingSessionStartResponseParams,
    UrlAvailability,
};
use osp::session::{
    ControllerAuthenticator, ControllerEvent, MediaStreamKind, OspControllerEngine,
    OspReceiverConfig, OspReceiverEngine, ProtoError, ReceiverAuthenticator, ReceiverEvent,
    SessionKey, SessionMode, StreamTarget,
};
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
        .queue_video_frame_with_hdr_metadata(0, Some(3_000), true, vec![0x65], Some(vec![9]))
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
