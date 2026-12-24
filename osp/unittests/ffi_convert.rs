// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Tests for Rust <-> `cxx` FFI struct and enum conversions.

use crate::streaming_messages::{hdr10_color, hdr_capabilities, hdr_remoting_offer};
use osp::messages::{
    AudioEncodingOffer, BitstreamFormat, DataEncodingOffer, MediaError, MediaErrorCode,
    RemotePlaybackState,
};
use osp::session::{
    MediaStreamKind, OutboundMessage, PlaybackControlUpdate, SessionMode, StreamTarget,
};
use osp_ffi::bridge::{
    FfiBitstreamFormat, FfiMediaErrorCode, FfiMediaStreamKind, FfiPlaybackControls,
    FfiRemotingOffer, FfiSessionMode, FfiStreamRoute,
};
use osp_ffi::convert::{
    audio_offer_to_ffi, capabilities_from_ffi, capabilities_to_ffi, color_from_ffi, color_to_ffi,
    control_update_to_ffi, controls_from_ffi, data_offer_to_ffi, map_bitstream_from_ffi,
    map_bitstream_to_ffi, map_error_code_from_ffi, map_error_code_to_ffi, map_mode, map_target,
    offer_from_ffi, remote_state_to_ffi,
};
use rust_gtest_interop::prelude::*;

#[gtest(OspTest, FfiConvertCapabilitiesAndHdrColorRoundtrip)]
fn test_ffi_convert_capabilities_and_hdr_color() {
    let caps = hdr_capabilities();
    let ffi_caps = capabilities_to_ffi(caps.clone());
    expect_eq!(capabilities_from_ffi(ffi_caps), caps);

    let color = hdr10_color();
    let ffi_color = color_to_ffi(color);
    expect_eq!(color_from_ffi(ffi_color), color);

    expect_eq!(
        map_bitstream_from_ffi(map_bitstream_to_ffi(BitstreamFormat::AnnexB)),
        BitstreamFormat::AnnexB
    );
    expect_eq!(
        map_bitstream_from_ffi(FfiBitstreamFormat::LengthPrefixed),
        BitstreamFormat::LengthPrefixed
    );
    expect_eq!(
        map_error_code_from_ffi(map_error_code_to_ffi(MediaErrorCode::DecodeError)),
        MediaErrorCode::DecodeError
    );
    expect_eq!(
        map_error_code_from_ffi(FfiMediaErrorCode::NetworkError),
        MediaErrorCode::NetworkError
    );
}

#[gtest(OspTest, FfiConvertStreamTargetsOffersControlsAndState)]
fn test_ffi_convert_targets_offers_controls_and_state() {
    let ctrl_chunk = map_target(OutboundMessage::control(vec![1, 2]));
    expect_eq!(ctrl_chunk.route, FfiStreamRoute::ControlStream);

    let media_chunk = map_target(OutboundMessage::new(
        StreamTarget::OrderedMediaStream {
            epoch_id: 4,
            kind: MediaStreamKind::DataPrefetch,
            encoding_id: 30,
        },
        vec![3],
    ));
    expect_eq!(media_chunk.route, FfiStreamRoute::OrderedMediaStream);
    expect_eq!(media_chunk.media_kind, FfiMediaStreamKind::DataPrefetch);
    expect_eq!(media_chunk.epoch_id, 4);

    let mir_chunk = map_target(OutboundMessage::new(
        StreamTarget::PerFrameUnidirectional {
            sequence_number: 7,
            is_keyframe: true,
            deadline_us: 99,
        },
        vec![4],
    ));
    expect_eq!(mir_chunk.route, FfiStreamRoute::PerFrameUnidirectional);
    expect_eq!(map_mode(SessionMode::Remoting), FfiSessionMode::Remoting);

    let rust_offer = hdr_remoting_offer();
    let ffi_audio = audio_offer_to_ffi(AudioEncodingOffer { ..rust_offer.audio[0].clone() });
    let ffi_data = data_offer_to_ffi(DataEncodingOffer { ..rust_offer.data[0].clone() });
    let rebuilt = offer_from_ffi(FfiRemotingOffer {
        audio: vec![ffi_audio],
        data: vec![ffi_data],
        ..Default::default()
    });
    expect_eq!(rebuilt.audio, rust_offer.audio);
    expect_eq!(rebuilt.data, rust_offer.data);

    let ctrls = controls_from_ffi(FfiPlaybackControls {
        has_paused: true,
        paused: true,
        has_seek_seconds: true,
        seek_seconds: 12.0,
        caption_text: "hi".to_owned(),
        has_force_sdr: true,
        force_sdr: true,
        ..Default::default()
    });
    expect_eq!(ctrls.paused, Some(true));
    expect_eq!(ctrls.changed_text_tracks.len(), 1);

    let ffi_upd = control_update_to_ffi(PlaybackControlUpdate {
        epoch_id: 2,
        paused: Some(true),
        muted: Some(false),
        volume: Some(0.5),
        seek_seconds: Some(3.0),
        playback_rate: Some(1.5),
        added_cues: Vec::new(),
        presented_data_frame: Some(9),
        force_sdr: Some(true),
        target_buffer_us: Some(250_000),
    });
    expect_true!(ffi_upd.has_paused);
    expect_eq!(ffi_upd.presented_data_frame, 9);

    let ffi_state = remote_state_to_ffi(RemotePlaybackState {
        position: Some(5.0),
        error: Some(MediaError { code: MediaErrorCode::DecodeError, message: "bad".to_owned() }),
        ..Default::default()
    });
    expect_true!(ffi_state.has_error);
    expect_eq!(ffi_state.error_code, FfiMediaErrorCode::DecodeError);
}
