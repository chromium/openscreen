// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Tests for OSP message framing, agent, auth, and presentation messages.

use osp::cbor::{CborError, CborReader, CborWriter};
use osp::messages::{
    decode_framed_message, encode_framed_message, AgentCapabilities, AgentInfo,
    AuthSpake2PskStatus, AuthStatusResult, ConnectionMessage, MessageDemuxer, OspMessage,
    OspResult, UrlAvailability,
};
use osp::varuint::{encode_varuint, MessageType, VarUintError};
use rust_gtest_interop::prelude::*;

/// Encodes and decodes `msg`, checking that the whole frame is consumed.
pub(crate) fn roundtrip(msg: &OspMessage) -> OspMessage {
    let wire = encode_framed_message(msg).expect("encodes");
    let (decoded, consumed) = decode_framed_message(&wire).expect("decodes");
    assert_eq!(consumed, wire.len());
    decoded
}

#[gtest(OspTest, CborSkipsUnknownForwardCompatibleMapKeys)]
fn test_cbor_skips_unknown_map_keys() {
    let mut raw = Vec::new();
    encode_varuint(10, &mut raw).unwrap();
    let mut mw = CborWriter::new();
    mw.write_map_header(2);
    mw.write_uint(0);
    mw.write_uint(42);
    mw.write_uint(99);
    mw.write_array_header(3);
    mw.write_str("future-extension");
    mw.write_int(-7);
    mw.write_f64(3.5);
    raw.extend_from_slice(&mw.into_bytes());

    let (msg, consumed) = decode_framed_message(&raw).expect("decodes with unknown key");
    expect_eq!(consumed, raw.len());
    expect_eq!(msg, OspMessage::AgentInfoRequest { request_id: 42 });

    let mut r = CborReader::new(&raw[1..]);
    r.skip_value().expect("skip_value skips entire map");
    expect_eq!(r.position(), raw.len() - 1);
}

#[gtest(OspTest, AgentAndPresentationMessagesRoundtrip)]
fn test_agent_and_presentation_messages_roundtrip() {
    let msgs = [
        OspMessage::AgentInfoResponse {
            request_id: 1,
            agent_info: AgentInfo {
                display_name: "Living Room TV".to_owned(),
                model_name: "Model X".to_owned(),
                capabilities: AgentCapabilities::RECEIVE_PRESENTATION
                    | AgentCapabilities::RECEIVE_REMOTE_PLAYBACK,
                state_token: "token".to_owned(),
                locales: vec!["en-US".to_owned()],
            },
        },
        OspMessage::PresentationUrlAvailabilityResponse {
            request_id: 2,
            availabilities: vec![UrlAvailability::Available, UrlAvailability::Invalid],
        },
        OspMessage::PresentationStartResponse {
            request_id: 3,
            result: OspResult::Success,
            connection_id: 9,
        },
        OspMessage::PresentationTerminationResponse {
            request_id: 4,
            result: OspResult::Terminating,
        },
    ];
    for msg in &msgs {
        expect_eq!(&roundtrip(msg), msg);
    }
}

#[gtest(OspTest, DemuxerReassemblesChunkedControlMessages)]
fn test_demuxer_reassembles_chunked_control_messages() {
    let m1 = OspMessage::PresentationStartRequest {
        request_id: 7,
        presentation_id: "pres-1".to_owned(),
        url: "https://example.com/receiver.html".to_owned(),
    };
    let m2 = OspMessage::PresentationConnectionMessage {
        connection_id: 3,
        message: ConnectionMessage::Text("hello".to_owned()),
    };
    let mut wire = encode_framed_message(&m1).unwrap();
    wire.extend_from_slice(&encode_framed_message(&m2).unwrap());

    let mut demux = MessageDemuxer::new();
    let mut decoded = Vec::new();
    for (idx, chunk) in wire.chunks(5).enumerate() {
        let is_last = (idx + 1) * 5 >= wire.len();
        decoded.extend(demux.push_stream_data(2, chunk, is_last).unwrap());
    }
    expect_eq!(decoded, vec![m1, m2]);
}

#[gtest(OspTest, AuthAndPresentationVariantsRoundtripAndDefaultDemuxer)]
fn test_auth_and_presentation_variants_roundtrip() {
    let msgs = [
        OspMessage::AuthSpake2Handshake {
            initiation_token: Some("init-tok".to_owned()),
            psk_status: AuthSpake2PskStatus::PskInput,
            public_value: vec![1, 2, 3, 4],
        },
        OspMessage::AuthSpake2Handshake {
            initiation_token: None,
            psk_status: AuthSpake2PskStatus::PskShown,
            public_value: vec![5, 6],
        },
        OspMessage::AuthSpake2Confirmation { confirmation_value: vec![9, 8, 7] },
        OspMessage::AuthStatus { result: AuthStatusResult::Authenticated },
        OspMessage::PresentationUrlAvailabilityRequest {
            request_id: 11,
            urls: vec!["https://example.com".to_owned()],
            watch_duration_us: 5_000_000,
            watch_id: 42,
        },
        OspMessage::PresentationTerminationRequest {
            request_id: 12,
            presentation_id: "pres-1".to_owned(),
            reason: 100,
        },
    ];
    let mut demux = MessageDemuxer::default();
    for msg in &msgs {
        expect_eq!(&roundtrip(msg), msg);
        let wire = encode_framed_message(msg).unwrap();
        let decoded = demux.push_stream_data(1, &wire, false).unwrap();
        expect_eq!(decoded, vec![msg.clone()]);
    }

    // Verify `PresentationConnectionMessage` also decodes `MajorType::Bytes`
    // payloads.
    let mut raw = Vec::new();
    encode_varuint(MessageType::PresentationConnectionMessage as u64, &mut raw).unwrap();
    let mut w = CborWriter::new();
    w.write_map_header(2);
    w.write_uint(0);
    w.write_uint(77);
    w.write_uint(1);
    w.write_bytes(b"binary-text");
    raw.extend_from_slice(&w.into_bytes());
    let (decoded_conn, _) = decode_framed_message(&raw).unwrap();
    expect_eq!(
        decoded_conn,
        OspMessage::PresentationConnectionMessage {
            connection_id: 77,
            message: ConnectionMessage::Bytes(b"binary-text".to_vec()),
        }
    );
}

/// Frames a CBOR payload built by `build` with the type key `type_key`.
fn frame(type_key: u64, build: impl FnOnce(&mut CborWriter)) -> Vec<u8> {
    let mut raw = Vec::new();
    encode_varuint(type_key, &mut raw).unwrap();
    let mut w = CborWriter::new();
    build(&mut w);
    raw.extend_from_slice(&w.into_bytes());
    raw
}

#[gtest(OspTest, ConnectionMessageKeepsBinaryAndText)]
fn test_connection_message_keeps_binary_and_text() {
    // `FF 00` is not valid UTF-8, so it only survives as a byte string.
    let binary = OspMessage::PresentationConnectionMessage {
        connection_id: 5,
        message: ConnectionMessage::Bytes(vec![0xff, 0x00]),
    };
    let wire = encode_framed_message(&binary).unwrap();
    expect_true!(wire.ends_with(&[0x01, 0x42, 0xff, 0x00]));
    expect_eq!(roundtrip(&binary), binary);

    let text = OspMessage::PresentationConnectionMessage {
        connection_id: 5,
        message: ConnectionMessage::Text("ok".to_owned()),
    };
    let wire = encode_framed_message(&text).unwrap();
    expect_true!(wire.ends_with(&[0x01, 0x62, b'o', b'k']));
    expect_eq!(roundtrip(&text), text);

    // The message is required, and must be a byte or text string.
    let missing = frame(MessageType::PresentationConnectionMessage as u64, |w| {
        w.write_map_header(1);
        w.write_uint(0);
        w.write_uint(5);
    });
    expect_eq!(decode_framed_message(&missing), Err(CborError::Malformed));
    let wrong_type = frame(MessageType::PresentationConnectionMessage as u64, |w| {
        w.write_map_header(2);
        w.write_uint(0);
        w.write_uint(5);
        w.write_uint(1);
        w.write_uint(7);
    });
    expect_eq!(decode_framed_message(&wrong_type), Err(CborError::Malformed));
}

#[gtest(OspTest, MessageDecoderRejectsMissingAndMistypedKeys)]
fn test_message_decoder_rejects_missing_and_mistyped_keys() {
    let empty = frame(MessageType::AgentInfoRequest as u64, |w| w.write_map_header(0));
    expect_eq!(decode_framed_message(&empty), Err(CborError::Malformed));

    let mistyped = frame(MessageType::AgentInfoRequest as u64, |w| {
        w.write_map_header(1);
        w.write_uint(0);
        w.write_str("x");
    });
    expect_eq!(decode_framed_message(&mistyped), Err(CborError::Malformed));

    let not_a_map = frame(MessageType::AgentInfoRequest as u64, |w| w.write_uint(0));
    expect_eq!(decode_framed_message(&not_a_map), Err(CborError::Malformed));
}

#[gtest(OspTest, MessageDecoderHandlesUnknownEnumValues)]
fn test_message_decoder_handles_unknown_enum_values() {
    // `auth-status-result` has no value 6.
    let auth_status = frame(MessageType::AuthStatus as u64, |w| {
        w.write_map_header(1);
        w.write_uint(0);
        w.write_uint(6);
    });
    expect_eq!(decode_framed_message(&auth_status), Err(CborError::Malformed));

    // An unknown `result` decodes as `UnknownError`.
    let start_response = frame(MessageType::PresentationStartResponse as u64, |w| {
        w.write_map_header(3);
        w.write_uint(0);
        w.write_uint(1);
        w.write_uint(1);
        w.write_uint(5);
        w.write_uint(2);
        w.write_uint(9);
    });
    let (msg, _) = decode_framed_message(&start_response).unwrap();
    expect_eq!(
        msg,
        OspMessage::PresentationStartResponse {
            request_id: 1,
            result: OspResult::UnknownError,
            connection_id: 9,
        }
    );

    // Unknown capabilities are skipped.
    let agent_info = frame(MessageType::AgentInfoResponse as u64, |w| {
        w.write_map_header(2);
        w.write_uint(0);
        w.write_uint(1);
        w.write_uint(1);
        w.write_map_header(1);
        w.write_uint(2);
        w.write_array_header(2);
        w.write_uint(3);
        w.write_uint(99);
    });
    let (msg, _) = decode_framed_message(&agent_info).unwrap();
    expect_eq!(
        msg,
        OspMessage::AgentInfoResponse {
            request_id: 1,
            agent_info: AgentInfo {
                capabilities: AgentCapabilities::RECEIVE_PRESENTATION,
                ..AgentInfo::default()
            },
        }
    );
}

#[gtest(OspTest, MessageDecoderReportsUnsupportedTypes)]
fn test_message_decoder_reports_unsupported_types() {
    // `agent-status-request` is an OSP message that this crate does not decode
    // yet, and 9999 is not an OSP message at all.
    for type_key in [MessageType::AgentStatusRequest as u64, 9999] {
        let raw = frame(type_key, |w| w.write_map_header(0));
        expect_eq!(
            decode_framed_message(&raw),
            Err(CborError::VarUint(VarUintError::UnknownMessageType(type_key)))
        );
    }
}

#[gtest(OspTest, MessageDecoderReportsIncompleteFrames)]
fn test_message_decoder_reports_incomplete_frames() {
    expect_eq!(decode_framed_message(&[]), Err(CborError::Incomplete));

    // `auth-status` has a two-byte type key.
    let wire =
        encode_framed_message(&OspMessage::AuthStatus { result: AuthStatusResult::Authenticated })
            .unwrap();
    for len in 1..wire.len() {
        expect_eq!(decode_framed_message(&wire[..len]), Err(CborError::Incomplete));
    }
}

#[gtest(OspTest, DemuxerLimitsOnlyPartialMessages)]
fn test_demuxer_limits_only_partial_messages() {
    let msg = OspMessage::AgentInfoRequest { request_id: 1 };
    let wire = encode_framed_message(&msg).unwrap();
    let mut three = wire.repeat(3);
    let limit = three.len() - 1;

    // Complete messages do not count toward the limit, however much data
    // arrives at once.
    let mut demux = MessageDemuxer::with_max_buffer_bytes(limit);
    expect_eq!(demux.push_stream_data(1, &three, false), Ok(vec![msg.clone(); 3]));

    // A partial message may fill the limit but not exceed it.
    let start = OspMessage::PresentationStartRequest {
        request_id: 2,
        presentation_id: "p".repeat(limit),
        url: "https://example.com".to_owned(),
    };
    let start_wire = encode_framed_message(&start).unwrap();
    expect_eq!(demux.push_stream_data(2, &start_wire[..limit], false), Ok(vec![]));
    expect_eq!(
        demux.push_stream_data(2, &start_wire[limit..limit + 1], false),
        Err(CborError::LimitExceeded)
    );

    // A complete message followed by a partial one that is too long.
    three.extend_from_slice(&start_wire[..limit + 1]);
    expect_eq!(demux.push_stream_data(3, &three, false), Err(CborError::LimitExceeded));
}

#[gtest(OspTest, DemuxerDropsStreamStateOnFinErrorAndReset)]
fn test_demuxer_drops_stream_state_on_fin_error_and_reset() {
    let a = OspMessage::AgentInfoRequest { request_id: 1 };
    let b = OspMessage::AuthStatus { result: AuthStatusResult::Timeout };
    let a_wire = encode_framed_message(&a).unwrap();
    let b_wire = encode_framed_message(&b).unwrap();
    let mut demux = MessageDemuxer::new();

    // Streams are independent.
    expect_eq!(demux.push_stream_data(1, &a_wire[..1], false), Ok(vec![]));
    expect_eq!(demux.push_stream_data(2, &b_wire, false), Ok(vec![b.clone()]));
    expect_eq!(demux.push_stream_data(1, &a_wire[1..], false), Ok(vec![a.clone()]));

    // A fin in the middle of a message fails, and the stream starts over.
    expect_eq!(demux.push_stream_data(1, &a_wire[..1], true), Err(CborError::Malformed));
    expect_eq!(demux.push_stream_data(1, &b_wire, true), Ok(vec![b.clone()]));

    // A reset drops the partial message.
    expect_eq!(demux.push_stream_data(1, &a_wire[..1], false), Ok(vec![]));
    demux.reset_stream(1);
    expect_eq!(demux.push_stream_data(1, &b_wire, false), Ok(vec![b.clone()]));

    // A decode error fails the stream, even after a good message.
    let mut bad = a_wire.clone();
    bad.extend_from_slice(&frame(MessageType::AuthStatus as u64, |w| {
        w.write_map_header(1);
        w.write_uint(0);
        w.write_uint(6);
    }));
    expect_eq!(demux.push_stream_data(3, &bad, false), Err(CborError::Malformed));
    expect_eq!(demux.push_stream_data(3, &a_wire, false), Ok(vec![a]));
}

#[gtest(OspTest, AgentCapabilitiesBitsetDeduplicatesAndEncodesCanonically)]
fn test_agent_capabilities_bitset() {
    let mut caps = AgentCapabilities::SEND_STREAMING;
    expect_false!(caps.is_empty());
    expect_true!(caps.contains(AgentCapabilities::SEND_STREAMING));
    expect_false!(caps.contains(AgentCapabilities::RECEIVE_AUDIO));

    caps.insert(AgentCapabilities::RECEIVE_AUDIO);
    caps.insert(AgentCapabilities::RECEIVE_AUDIO);
    caps.remove(AgentCapabilities::SEND_STREAMING);
    expect_eq!(caps.iter().collect::<Vec<_>>(), vec![AgentCapabilities::RECEIVE_AUDIO]);
    expect_true!(format!("{caps:?}").contains("RECEIVE_AUDIO"));

    let a = AgentCapabilities::RECEIVE_STREAMING | AgentCapabilities::RECEIVE_AUDIO;
    let b = AgentCapabilities::RECEIVE_AUDIO | AgentCapabilities::RECEIVE_STREAMING;
    expect_eq!(a, b);
    expect_true!(AgentCapabilities::empty().is_empty());
    expect_eq!(AgentCapabilities::default(), AgentCapabilities::empty());

    // Roundtrip all eight W3C OSP capabilities and verify canonical ascending
    // wire order `[1, 2, 3, 4, 5, 6, 7, 8]`.
    let all_caps = OspMessage::AgentInfoResponse {
        request_id: 6,
        agent_info: AgentInfo { capabilities: AgentCapabilities::all(), ..AgentInfo::default() },
    };
    expect_eq!(roundtrip(&all_caps), all_caps);
    let all_wire = encode_framed_message(&all_caps).unwrap();
    expect_true!(all_wire.windows(9).any(|w| w == [0x88, 1, 2, 3, 4, 5, 6, 7, 8]));

    // Decode out-of-order entries with 1,024 duplicate `RECEIVE_AUDIO` (1)
    // entries plus unknown 99.
    let agent_info = frame(MessageType::AgentInfoResponse as u64, |w| {
        w.write_map_header(2);
        w.write_uint(0);
        w.write_uint(7);
        w.write_uint(1);
        w.write_map_header(1);
        w.write_uint(2);
        w.write_array_header(1026);
        w.write_uint(3);
        w.write_uint(99);
        for _ in 0..1024 {
            w.write_uint(1);
        }
    });
    let (decoded, _) = decode_framed_message(&agent_info).unwrap();
    let expected = OspMessage::AgentInfoResponse {
        request_id: 7,
        agent_info: AgentInfo {
            capabilities: AgentCapabilities::RECEIVE_AUDIO
                | AgentCapabilities::RECEIVE_PRESENTATION,
            ..AgentInfo::default()
        },
    };
    expect_eq!(decoded, expected);

    // Re-encoding emits canonical ascending order `[1, 3]` -> `[0x82, 0x01,
    // 0x03]`.
    let reencoded = encode_framed_message(&decoded).unwrap();
    expect_true!(reencoded.windows(3).any(|w| w == [0x82, 0x01, 0x03]));

    // Non-uint entry fails cleanly.
    let bad = frame(MessageType::AgentInfoResponse as u64, |w| {
        w.write_map_header(2);
        w.write_uint(0);
        w.write_uint(7);
        w.write_uint(1);
        w.write_map_header(1);
        w.write_uint(2);
        w.write_array_header(1);
        w.write_str("bad");
    });
    expect_eq!(decode_framed_message(&bad), Err(CborError::Malformed));
}
