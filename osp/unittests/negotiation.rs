// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Tests for receiver capability generation and stream offer negotiation.

use crate::streaming_messages::{hdr_capabilities, hdr_remoting_offer};
use osp::messages::{MediaStreamOffer, VideoEncodingOffer, VideoResolution};
use osp::session::{
    build_capabilities, negotiate_offers, same_codec_family, OspReceiverConfig, SessionKey,
};
use rust_gtest_interop::prelude::*;

#[gtest(OspTest, SameCodecFamilyMatchesCompatibleProfiles)]
fn test_same_codec_family() {
    expect_true!(same_codec_family("hev1.2.4.L153.B0", "hvc1.1.6.L93.B0"));
    expect_true!(same_codec_family("avc3.640028", "AVC1.42C01F"));
    expect_true!(same_codec_family("dvhe.05.07", "dvh1.05.07"));
    expect_false!(same_codec_family("avc1.42C01F", "hev1.2.4.L153.B0"));
}

#[gtest(OspTest, BuildCapabilitiesUsesDefaultsOrCustomOverride)]
fn test_build_capabilities() {
    let default_caps = build_capabilities(&OspReceiverConfig::default());
    expect_eq!(default_caps.receive_audio.len(), 2);
    expect_eq!(default_caps.receive_video.len(), 2);
    expect_eq!(default_caps.receive_data_types, vec!["cast.interactive.input.v1"]);

    let custom_caps = hdr_capabilities();
    let cfg = OspReceiverConfig { capabilities: Some(custom_caps.clone()), ..Default::default() };
    expect_eq!(build_capabilities(&cfg), custom_caps);
}

#[gtest(OspTest, NegotiateOffersSelectsMultiTrackHdrAndRejectsUnsupported)]
fn test_negotiate_offers_hdr_and_rejection() {
    let cfg = OspReceiverConfig { capabilities: Some(hdr_capabilities()), ..Default::default() };
    let negotiated = negotiate_offers(&cfg, &[hdr_remoting_offer()]);
    expect_eq!(negotiated.requests.len(), 1);
    expect_eq!(negotiated.audio.as_ref().map(|a| a.encoding_id), Some(10));
    expect_eq!(negotiated.video.as_ref().map(|v| v.encoding_id), Some(20));
    expect_eq!(negotiated.data.as_ref().map(|d| d.encoding_id), Some(30));

    let unsupported = MediaStreamOffer {
        media_stream_id: 2,
        display_name: None,
        audio: Vec::new(),
        video: vec![VideoEncodingOffer {
            encoding_id: 99,
            codec_name: "vp09.00.10.08".to_owned(),
            time_scale: 90_000,
            ..Default::default()
        }],
        data: Vec::new(),
    };
    let rejected = negotiate_offers(&cfg, &[unsupported]);
    expect_true!(rejected.requests.is_empty());
    expect_true!(rejected.video.is_none());
}

#[gtest(OspTest, NegotiateOffersClampsDimensionsAndZeroTimeScale)]
fn test_negotiate_offers_clamping() {
    let cfg = OspReceiverConfig::default();
    let offer = MediaStreamOffer {
        media_stream_id: 1,
        display_name: None,
        audio: Vec::new(),
        video: vec![VideoEncodingOffer {
            encoding_id: 7,
            codec_name: "avc1.42C01F".to_owned(),
            time_scale: 0,
            resolution: Some(VideoResolution { width: u64::MAX, height: u64::MAX }),
            ..Default::default()
        }],
        data: Vec::new(),
    };
    let negotiated = negotiate_offers(&cfg, &[offer]);
    let video = negotiated.video.expect("video encoding should be selected");
    expect_eq!(video.time_scale, 1);
    expect_eq!(video.width, u32::MAX);
    expect_eq!(video.height, u32::MAX);
}

#[gtest(OspTest, SessionKeyRedactsDebugAndExposesBytes)]
fn test_session_key() {
    let key = SessionKey::new([0x42; 32]);
    expect_eq!(key.as_bytes(), &[0x42; 32]);
    expect_eq!(SessionKey::from([0x42; 32]), key);
    expect_eq!(format!("{key:?}"), "SessionKey([REDACTED])");
}
