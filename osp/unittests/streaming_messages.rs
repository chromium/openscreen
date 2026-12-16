// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Tests for streaming, remote playback, and frame messages, including the
//! Open Screen HDR remoting extensions.

use crate::messages::roundtrip;
use osp::cbor::{CborError, CborWriter};
use osp::messages::{
    decode_framed_message, encode_framed_message, AudioEncodingOffer, AudioFrame, BitstreamFormat,
    ChangedTextTrack, Chromaticity, ColorInfo, ContentLightLevel, DataEncodingOffer, DataFrame,
    DisplayCapability, MasteringDisplay, MediaError, MediaErrorCode, MediaStreamOffer,
    MediaStreamRequest, MediaTimelineRange, MessageDemuxer, OspMessage, OspResult, Ratio,
    ReceiveAudioCapability, ReceiveVideoCapability, ReceiverStatsAudio, ReceiverStatsVideo,
    RemotePlaybackControls, RemotePlaybackSource, RemotePlaybackState, StreamingBufferStatus,
    StreamingCapabilities, StreamingSessionStartParams, StreamingSessionStartResponseParams,
    TextTrackCue, TextTrackMode, VideoEncodingOffer, VideoEncodingRequest, VideoFrame,
    VideoHdrFormat, VideoResolution,
};
use osp::varuint::{encode_varuint, MessageType};
use rust_gtest_interop::prelude::*;

pub(crate) fn hdr10_color() -> ColorInfo {
    ColorInfo {
        color_primaries: Some(9),
        transfer_characteristics: Some(16),
        matrix_coefficients: Some(9),
        full_range: Some(false),
        mastering_display: Some(MasteringDisplay {
            red: Chromaticity { x: 35_400, y: 14_600 },
            green: Chromaticity { x: 8_500, y: 39_850 },
            blue: Chromaticity { x: 6_550, y: 2_300 },
            white_point: Chromaticity { x: 15_635, y: 16_450 },
            max_luminance: 10_000_000,
            min_luminance: 50,
        }),
        content_light_level: Some(ContentLightLevel {
            max_content_light_level: 1_000,
            max_frame_average_light_level: 400,
        }),
    }
}

pub(crate) fn hdr_remoting_offer() -> MediaStreamOffer {
    MediaStreamOffer {
        media_stream_id: 1,
        display_name: Some("Gallery".to_owned()),
        audio: vec![AudioEncodingOffer {
            encoding_id: 10,
            codec_name: "mp4a.40.2".to_owned(),
            time_scale: 48_000,
            default_duration: Some(1_024),
            codec_config: vec![vec![0x11, 0x90]],
            sample_rate: Some(48_000),
            channel_count: Some(2),
        }],
        video: vec![VideoEncodingOffer {
            encoding_id: 20,
            codec_name: "hvc1.2.4.L153.B0".to_owned(),
            time_scale: 90_000,
            default_rotation: Some(1),
            resolution: Some(VideoResolution { width: 3840, height: 2160 }),
            codec_config: vec![vec![0, 0, 0, 1, 0x40], vec![0, 0, 0, 1, 0x42]],
            frame_rate: Some(Ratio { antecedent: 60_000, consequent: 1_001 }),
            bitstream_format: Some(BitstreamFormat::AnnexB),
            color: Some(hdr10_color()),
            ..Default::default()
        }],
        data: vec![DataEncodingOffer {
            encoding_id: 30,
            data_type_name: "image/jpeg-r".to_owned(),
            time_scale: 1_000_000,
            default_duration: None,
            resolution: Some(VideoResolution { width: 8160, height: 6120 }),
            rotation: Some(3),
            max_frame_bytes: Some(32 * 1024 * 1024),
        }],
    }
}

/// Capabilities of an HEVC HDR receiver that accepts Ultra HDR stills and
/// drives an HLG display.
pub(crate) fn hdr_capabilities() -> StreamingCapabilities {
    StreamingCapabilities {
        receive_audio: vec![ReceiveAudioCapability {
            codec_name: "mp4a.40.2".to_owned(),
            max_audio_channels: Some(6),
            min_bit_rate: None,
        }],
        receive_video: vec![ReceiveVideoCapability {
            codec_name: "hev1.2.4.L153.B0".to_owned(),
            color_gamut: Some("rec2020".to_owned()),
            hdr_formats: vec![VideoHdrFormat {
                transfer_function: "pq".to_owned(),
                hdr_metadata: Some("smpte2094-40".to_owned()),
            }],
            ..Default::default()
        }],
        receive_data_types: vec!["image/jpeg-r".to_owned()],
        display: Some(DisplayCapability {
            max_resolution: Some(VideoResolution { width: 3840, height: 2160 }),
            max_refresh_rate: Some(Ratio { antecedent: 120, consequent: 1 }),
            hdr_formats: vec![VideoHdrFormat {
                transfer_function: "hlg".to_owned(),
                hdr_metadata: None,
            }],
        }),
    }
}

#[gtest(OspTest, AudioAndVideoFrameChunkedDemuxing)]
fn test_audio_and_video_frame_demuxing() {
    let m1 = OspMessage::AudioFrame(AudioFrame {
        encoding_id: 1,
        start_time: 48_000,
        payload: vec![0xaa, 0xbb, 0xcc],
        duration: Some(960),
    });
    let m2 = OspMessage::VideoFrame(VideoFrame {
        encoding_id: 2,
        sequence_number: 7,
        depends_on: vec![-1],
        start_time: 90_000,
        duration: Some(3_000),
        payload: vec![0x00, 0x00, 0x00, 0x01, 0x41],
        video_rotation: None,
        hdr_dynamic_metadata: None,
    });
    let mut wire = encode_framed_message(&m1).unwrap();
    wire.extend_from_slice(&encode_framed_message(&m2).unwrap());

    let mut demux = MessageDemuxer::new();
    let mut decoded = Vec::new();
    for (idx, chunk) in wire.chunks(3).enumerate() {
        let is_last = (idx + 1) * 3 >= wire.len();
        decoded.extend(demux.push_stream_data(6, chunk, is_last).unwrap());
    }
    expect_eq!(decoded, vec![m1, m2]);
}

#[gtest(OspTest, HdrRemotingExtensionsRoundtrip)]
fn test_hdr_remoting_extensions_roundtrip() {
    let start = OspMessage::RemotePlaybackStartRequest {
        request_id: 4,
        remote_playback_id: 9,
        sources: vec![RemotePlaybackSource {
            url: "https://example.com/photo.jpg".to_owned(),
            extended_mime_type: "image/jpeg-r".to_owned(),
        }],
        controls: Some(RemotePlaybackControls {
            paused: Some(false),
            seek: Some(12.5),
            presented_data_frame: Some(3),
            force_sdr: Some(true),
            target_buffer_us: Some(2_000_000),
            ..Default::default()
        }),
        remoting: Some(StreamingSessionStartParams {
            streaming_session_id: 7,
            stream_offers: vec![hdr_remoting_offer()],
            desired_stats_interval_us: 250_000,
        }),
    };
    expect_eq!(roundtrip(&start), start);

    let caps = OspMessage::StreamingCapabilitiesResponse {
        request_id: 5,
        capabilities: hdr_capabilities(),
    };
    expect_eq!(roundtrip(&caps), caps);

    let frame = OspMessage::VideoFrame(VideoFrame {
        encoding_id: 20,
        sequence_number: 1,
        depends_on: vec![-1],
        start_time: 1_500,
        duration: Some(1_500),
        payload: vec![0, 0, 0, 1, 0x02],
        video_rotation: None,
        hdr_dynamic_metadata: Some(vec![0xb5, 0x00, 0x3c, 0x00, 0x01, 0x04]),
    });
    expect_eq!(roundtrip(&frame), frame);

    let state = OspMessage::RemotePlaybackStateEvent {
        remote_playback_id: 9,
        state: RemotePlaybackState {
            error: Some(MediaError {
                code: MediaErrorCode::DecodeError,
                message: "HEVC Main10 decoder unavailable".to_owned(),
            }),
            position: Some(1.0),
            ..Default::default()
        },
    };
    expect_eq!(roundtrip(&state), state);

    let stats = OspMessage::StreamingSessionReceiverStatsEvent {
        streaming_session_id: 7,
        system_time_us: 1_000,
        audio: vec![ReceiverStatsAudio {
            encoding_id: 10,
            cumulative_received_duration_us: Some(2_000_000),
            cumulative_lost_duration_us: Some(0),
            remote_buffer_status: Some(StreamingBufferStatus::EnoughData),
            ..Default::default()
        }],
        video: vec![ReceiverStatsVideo {
            encoding_id: 20,
            cumulative_decoded_frames: Some(120),
            keyframe_needed: Some(true),
            target_playout_delay_us: Some(200_000),
            ..Default::default()
        }],
    };
    expect_eq!(roundtrip(&stats), stats);
}

#[gtest(OspTest, ExtensionKeysStartAtOneHundred)]
fn test_extension_keys_start_at_one_hundred() {
    // `video-encoding-offer` with only required fields plus `resolution`
    // must encode the extension under key 100, not a spec-reserved key.
    let offer = MediaStreamOffer {
        media_stream_id: 1,
        video: vec![VideoEncodingOffer {
            encoding_id: 1,
            codec_name: "vp09.00.10.08".to_owned(),
            time_scale: 90_000,
            resolution: Some(VideoResolution { width: 2, height: 1 }),
            ..Default::default()
        }],
        ..Default::default()
    };
    let msg = OspMessage::StreamingSessionStartRequest {
        request_id: 1,
        params: StreamingSessionStartParams {
            streaming_session_id: 1,
            stream_offers: vec![offer],
            desired_stats_interval_us: 0,
        },
    };
    let wire = encode_framed_message(&msg).unwrap();
    // Key 100 (0x18 0x64) followed by `video-resolution` {0: 1, 1: 2}.
    let needle = [0x18, 0x64, 0xa2, 0x00, 0x01, 0x01, 0x02];
    expect_true!(wire.windows(needle.len()).any(|w| w == needle));
}

#[gtest(OspTest, DemuxerHonorsConfiguredBufferLimit)]
fn test_demuxer_honors_configured_buffer_limit() {
    let big = OspMessage::DataFrame(DataFrame {
        encoding_id: 1,
        payload: vec![0x5a; 64],
        ..Default::default()
    });
    let big_wire = encode_framed_message(&big).unwrap();
    // Extension key 100 (0x18 0x64) is omitted when `rotation` is `None`.
    expect_false!(big_wire.windows(2).any(|w| w == [0x18, 0x64]));
    // The limit applies to a partial message waiting for more data.
    let (head, tail) = big_wire.split_at(big_wire.len() - 1);
    let mut small = MessageDemuxer::with_max_buffer_bytes(32);
    expect_eq!(small.push_stream_data(1, head, false), Err(CborError::LimitExceeded));
    let mut roomy = MessageDemuxer::with_max_buffer_bytes(head.len());
    expect_eq!(roomy.push_stream_data(1, head, false), Ok(vec![]));
    expect_eq!(roomy.push_stream_data(1, tail, true), Ok(vec![big]));

    // `DataFrame` with `rotation: Some(1)` roundtrips and emits key 100.
    let rotated = OspMessage::DataFrame(DataFrame {
        encoding_id: 30,
        sequence_number: Some(2),
        start_time: Some(0),
        duration: None,
        payload: vec![0xff, 0xd8],
        rotation: Some(1),
    });
    let rotated_wire = encode_framed_message(&rotated).unwrap();
    expect_true!(rotated_wire.windows(3).any(|w| w == [0x18, 0x64, 0x01]));
    expect_eq!(roundtrip(&rotated), rotated);
}

#[gtest(OspTest, StreamingAndRemotePlaybackControlMessagesRoundtrip)]
fn test_streaming_and_remote_playback_control_messages_roundtrip() {
    let msgs = [
        OspMessage::StreamingCapabilitiesRequest { request_id: 11 },
        OspMessage::StreamingSessionStartResponse {
            request_id: 12,
            params: StreamingSessionStartResponseParams {
                result: OspResult::Success,
                stream_requests: vec![MediaStreamRequest {
                    media_stream_id: 1,
                    audio_encoding_id: Some(10),
                    video: Some(VideoEncodingRequest {
                        encoding_id: 20,
                        target_resolution: Some(VideoResolution { width: 1920, height: 1080 }),
                        max_frames_per_second: Some(Ratio { antecedent: 60, consequent: 1 }),
                    }),
                    data_encoding_id: Some(30),
                }],
                desired_stats_interval_us: 100_000,
            },
        },
        OspMessage::StreamingSessionTerminateRequest { request_id: 13, streaming_session_id: 7 },
        OspMessage::StreamingSessionTerminateResponse { request_id: 14 },
        OspMessage::RemotePlaybackStartResponse {
            request_id: 15,
            state: Some(RemotePlaybackState { paused: Some(true), ..Default::default() }),
            remoting: Some(StreamingSessionStartResponseParams {
                result: OspResult::Success,
                stream_requests: Vec::new(),
                desired_stats_interval_us: 0,
            }),
        },
        OspMessage::RemotePlaybackModifyRequest {
            request_id: 16,
            remote_playback_id: 9,
            controls: RemotePlaybackControls {
                source: Some(RemotePlaybackSource {
                    url: "https://example.com/movie.mp4".to_owned(),
                    extended_mime_type: "video/mp4; codecs=\"avc1.640028\"".to_owned(),
                }),
                paused: Some(false),
                muted: Some(false),
                volume: Some(0.8),
                changed_text_tracks: vec![ChangedTextTrack {
                    id: "en".to_owned(),
                    mode: TextTrackMode::Showing,
                    added_cues: vec![TextTrackCue {
                        id: "cue-1".to_owned(),
                        range: MediaTimelineRange { start: 1.0, end: 4.5 },
                        text: "Hello".to_owned(),
                    }],
                    removed_cue_ids: vec!["cue-0".to_owned()],
                }],
                ..Default::default()
            },
        },
        OspMessage::RemotePlaybackModifyResponse {
            request_id: 17,
            result: OspResult::TransientError,
            state: None,
        },
        OspMessage::RemotePlaybackTerminationRequest {
            request_id: 18,
            remote_playback_id: 9,
            reason: 11,
        },
        OspMessage::RemotePlaybackTerminationResponse {
            request_id: 19,
            result: OspResult::Success,
        },
    ];
    for msg in &msgs {
        expect_eq!(&roundtrip(msg), msg);
    }
}

#[gtest(OspTest, StreamingMessageValidationAndForwardCompat)]
fn test_streaming_message_validation_and_forward_compat() {
    // 3-element `AudioFrame` when `duration` is `None`.
    let no_dur = OspMessage::AudioFrame(AudioFrame {
        encoding_id: 3,
        start_time: 960,
        payload: vec![1, 2],
        duration: None,
    });
    expect_eq!(roundtrip(&no_dur), no_dur);

    // `AudioFrame` with an unknown optional map key and an extra trailing array
    // item skips both cleanly; repeated key 0 keeps its last value.
    let mut wire = Vec::new();
    encode_varuint(MessageType::AudioFrame as u64, &mut wire).unwrap();
    let mut w = CborWriter::new();
    w.write_array_header(5);
    w.write_uint(3);
    w.write_uint(960);
    w.write_bytes(&[1, 2]);
    w.write_map_header(3);
    w.write_uint(0);
    w.write_uint(111);
    w.write_uint(99);
    w.write_str("ignored-ext");
    w.write_uint(0);
    w.write_uint(480);
    w.write_str("ignored-trailing-element");
    wire.extend_from_slice(&w.into_bytes());
    let (decoded, consumed) = decode_framed_message(&wire).expect("skips unknown fields");
    expect_eq!(consumed, wire.len());
    expect_eq!(
        decoded,
        OspMessage::AudioFrame(AudioFrame {
            encoding_id: 3,
            start_time: 960,
            payload: vec![1, 2],
            duration: Some(480),
        })
    );

    // 2-element `AudioFrame` is rejected.
    let mut bad_audio = Vec::new();
    encode_varuint(MessageType::AudioFrame as u64, &mut bad_audio).unwrap();
    let mut bw = CborWriter::new();
    bw.write_array_header(2);
    bw.write_uint(3);
    bw.write_uint(960);
    bad_audio.extend_from_slice(&bw.into_bytes());
    expect_eq!(decode_framed_message(&bad_audio), Err(CborError::Malformed));

    // `receive_data_types` rejects an empty wrapper map `{}` and keeps the
    // last value if key 0 repeats.
    let mut empty_dt = Vec::new();
    encode_varuint(MessageType::StreamingCapabilitiesResponse as u64, &mut empty_dt).unwrap();
    let mut dw = CborWriter::new();
    dw.write_map_header(2);
    dw.write_uint(0);
    dw.write_uint(1);
    dw.write_uint(1);
    dw.write_map_header(1);
    dw.write_uint(2);
    dw.write_array_header(1);
    dw.write_map_header(0);
    empty_dt.extend_from_slice(&dw.into_bytes());
    expect_eq!(decode_framed_message(&empty_dt), Err(CborError::Malformed));

    let mut dup_dt = Vec::new();
    encode_varuint(MessageType::StreamingCapabilitiesResponse as u64, &mut dup_dt).unwrap();
    let mut dup_w = CborWriter::new();
    dup_w.write_map_header(2);
    dup_w.write_uint(0);
    dup_w.write_uint(1);
    dup_w.write_uint(1);
    dup_w.write_map_header(1);
    dup_w.write_uint(2);
    dup_w.write_array_header(1);
    dup_w.write_map_header(2);
    dup_w.write_uint(0);
    dup_w.write_map_header(1);
    dup_w.write_uint(0);
    dup_w.write_str("old/type");
    dup_w.write_uint(0);
    dup_w.write_map_header(1);
    dup_w.write_uint(0);
    dup_w.write_str("image/jpeg-r");
    dup_dt.extend_from_slice(&dup_w.into_bytes());
    let (decoded_caps, _) = decode_framed_message(&dup_dt).expect("decodes repeated key 0");
    expect_eq!(
        decoded_caps,
        OspMessage::StreamingCapabilitiesResponse {
            request_id: 1,
            capabilities: StreamingCapabilities {
                receive_data_types: vec!["image/jpeg-r".to_owned()],
                ..Default::default()
            },
        }
    );

    // `cbor_array_codec!` rejects wrong-length arrays (`MediaError` expects 2).
    let mut bad_err = Vec::new();
    encode_varuint(MessageType::RemotePlaybackStateEvent as u64, &mut bad_err).unwrap();
    let mut ew = CborWriter::new();
    ew.write_map_header(2);
    ew.write_uint(0);
    ew.write_uint(1);
    ew.write_uint(1);
    ew.write_map_header(1);
    ew.write_uint(4);
    ew.write_array_header(1);
    ew.write_uint(3);
    bad_err.extend_from_slice(&ew.into_bytes());
    expect_eq!(decode_framed_message(&bad_err), Err(CborError::Malformed));

    // Embedded `remoting` inside `RemotePlaybackStartRequest` skips key 0 even
    // when its value is not an unsigned integer.
    let mut rp_remoting = Vec::new();
    encode_varuint(MessageType::RemotePlaybackStartRequest as u64, &mut rp_remoting).unwrap();
    let mut rw = CborWriter::new();
    rw.write_map_header(3);
    rw.write_uint(0);
    rw.write_uint(5);
    rw.write_uint(1);
    rw.write_uint(9);
    rw.write_uint(6);
    rw.write_map_header(2);
    rw.write_uint(0);
    rw.write_str("ignored");
    rw.write_uint(1);
    rw.write_uint(7);
    rp_remoting.extend_from_slice(&rw.into_bytes());
    let (decoded_rp, _) = decode_framed_message(&rp_remoting).expect("skips key 0 in embedded map");
    expect_eq!(
        decoded_rp,
        OspMessage::RemotePlaybackStartRequest {
            request_id: 5,
            remote_playback_id: 9,
            sources: Vec::new(),
            controls: None,
            remoting: Some(StreamingSessionStartParams {
                streaming_session_id: 7,
                stream_offers: Vec::new(),
                desired_stats_interval_us: 0,
            }),
        }
    );

    // `RemotePlaybackStartRequest` omits key 2 when `sources` is empty.
    let empty_sources = OspMessage::RemotePlaybackStartRequest {
        request_id: 5,
        remote_playback_id: 9,
        sources: Vec::new(),
        controls: None,
        remoting: None,
    };
    expect_eq!(roundtrip(&empty_sources), empty_sources);

    // Unknown `bitstream-format` values decode as `BitstreamFormat::Unknown`.
    let mut unk_fmt = Vec::new();
    encode_varuint(MessageType::StreamingSessionStartRequest as u64, &mut unk_fmt).unwrap();
    let mut fw = CborWriter::new();
    fw.write_map_header(3);
    fw.write_uint(0);
    fw.write_uint(1);
    fw.write_uint(1);
    fw.write_uint(2);
    fw.write_uint(2);
    fw.write_array_header(1);
    fw.write_map_header(2);
    fw.write_uint(0);
    fw.write_uint(1);
    fw.write_uint(3);
    fw.write_array_header(1);
    fw.write_map_header(4);
    fw.write_uint(0);
    fw.write_uint(20);
    fw.write_uint(1);
    fw.write_str("av01.0.08M.10");
    fw.write_uint(2);
    fw.write_uint(90_000);
    fw.write_uint(103);
    fw.write_uint(99);
    unk_fmt.extend_from_slice(&fw.into_bytes());
    let (decoded_fmt, _) = decode_framed_message(&unk_fmt).expect("unknown bitstream-format");
    expect_eq!(
        decoded_fmt,
        OspMessage::StreamingSessionStartRequest {
            request_id: 1,
            params: StreamingSessionStartParams {
                streaming_session_id: 2,
                stream_offers: vec![MediaStreamOffer {
                    media_stream_id: 1,
                    video: vec![VideoEncodingOffer {
                        encoding_id: 20,
                        codec_name: "av01.0.08M.10".to_owned(),
                        time_scale: 90_000,
                        bitstream_format: Some(BitstreamFormat::Unknown),
                        ..Default::default()
                    }],
                    ..Default::default()
                }],
                desired_stats_interval_us: 0,
            },
        }
    );
}
