// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Receiver configuration, capability advertisement, and stream offer
//! negotiation.

use osp_messages::{
    AudioEncodingOffer, BitstreamFormat, ColorInfo, DataEncodingOffer, MediaStreamOffer,
    MediaStreamRequest, Ratio, ReceiveAudioCapability, ReceiveVideoCapability,
    StreamingCapabilities, VideoEncodingRequest, VideoHdrFormat, VideoResolution,
    DEFAULT_MAX_STREAM_BUFFER_BYTES,
};

/// Configuration for a receiver's identity, decoder capabilities, and
/// buffering.
#[derive(Debug, Clone)]
pub struct OspReceiverConfig {
    pub display_name: String,
    pub model_name: String,
    pub max_width: u32,
    pub max_height: u32,
    pub max_fps: u32,
    /// Capabilities to advertise. When `None`, the engine advertises a generic
    /// H.264, HEVC, Opus, and AAC profile bounded by `max_width`,
    /// `max_height`, and `max_fps`. Embedders should fill this in from the
    /// platform decoders and display.
    pub capabilities: Option<StreamingCapabilities>,
    /// Largest unparsed message the engine buffers per stream. Raise this when
    /// accepting still images in data frames.
    pub max_stream_buffer_bytes: usize,
}

impl Default for OspReceiverConfig {
    fn default() -> Self {
        Self {
            display_name: "Open Screen Rust Receiver".to_owned(),
            model_name: "Open Screen OSP v1".to_owned(),
            max_width: 3840,
            max_height: 2160,
            max_fps: 60,
            capabilities: None,
            max_stream_buffer_bytes: DEFAULT_MAX_STREAM_BUFFER_BYTES,
        }
    }
}

/// Video encoding parameters accepted from a controller's stream offer.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NegotiatedVideoConfig {
    pub encoding_id: u64,
    pub codec_name: String,
    pub time_scale: u64,
    pub width: u32,
    pub height: u32,
    /// Codec setup buffers in decoder order.
    pub codec_config: Vec<Vec<u8>>,
    pub frame_rate: Option<Ratio>,
    pub rotation: Option<u64>,
    pub bitstream_format: Option<BitstreamFormat>,
    pub color: Option<ColorInfo>,
}

/// Encodings a receiver selected from a controller's `media-stream-offer`s.
#[derive(Debug, Clone, PartialEq)]
pub struct NegotiatedStreams {
    pub requests: Vec<MediaStreamRequest>,
    pub video: Option<NegotiatedVideoConfig>,
    pub audio: Option<AudioEncodingOffer>,
    pub data: Option<DataEncodingOffer>,
}

/// Returns whether two RFC 6381 codec strings name the same codec, ignoring
/// profile and level (for example `hev1.2.4.L153.B0` and `hvc1.1.6.L93.B0`).
#[must_use]
pub fn same_codec_family(a: &str, b: &str) -> bool {
    fn family(codec: &str) -> &str {
        match codec.split('.').next().unwrap_or(codec) {
            "avc3" => "avc1",
            "hev1" => "hvc1",
            "dvhe" => "dvh1",
            other => other,
        }
    }
    family(a).eq_ignore_ascii_case(family(b))
}

/// Builds the `StreamingCapabilities` advertised for `cfg`.
#[must_use]
pub fn build_capabilities(cfg: &OspReceiverConfig) -> StreamingCapabilities {
    if let Some(caps) = &cfg.capabilities {
        return caps.clone();
    }
    StreamingCapabilities {
        receive_audio: vec![
            ReceiveAudioCapability {
                codec_name: "opus".to_owned(),
                max_audio_channels: Some(2),
                min_bit_rate: Some(24_000),
            },
            ReceiveAudioCapability {
                codec_name: "mp4a.40.2".to_owned(),
                max_audio_channels: Some(6),
                min_bit_rate: Some(64_000),
            },
        ],
        receive_video: vec![
            ReceiveVideoCapability {
                codec_name: "avc1.640028".to_owned(),
                max_resolution: Some(VideoResolution {
                    width: u64::from(cfg.max_width),
                    height: u64::from(cfg.max_height),
                }),
                max_frames_per_second: Some(Ratio {
                    antecedent: u64::from(cfg.max_fps),
                    consequent: 1,
                }),
                color_gamut: Some("srgb".to_owned()),
                supports_scaling: Some(true),
                supports_rotation: Some(true),
                hdr_formats: Vec::new(),
            },
            ReceiveVideoCapability {
                codec_name: "hev1.2.4.L153.B0".to_owned(),
                max_resolution: Some(VideoResolution {
                    width: u64::from(cfg.max_width),
                    height: u64::from(cfg.max_height),
                }),
                max_frames_per_second: Some(Ratio {
                    antecedent: u64::from(cfg.max_fps),
                    consequent: 1,
                }),
                color_gamut: Some("rec2020".to_owned()),
                supports_scaling: Some(true),
                supports_rotation: Some(true),
                hdr_formats: vec![VideoHdrFormat {
                    transfer_function: "pq".to_owned(),
                    hdr_metadata: Some("smpte2086".to_owned()),
                }],
            },
        ],
        receive_data_types: vec!["cast.interactive.input.v1".to_owned()],
        display: None,
    }
}

/// Selects at most one audio, video, and data encoding across `offers`.
/// When this receiver advertises capabilities for a media type, only encodings
/// whose codec family (or data type) appears in them are accepted.
#[must_use]
pub fn negotiate_offers(cfg: &OspReceiverConfig, offers: &[MediaStreamOffer]) -> NegotiatedStreams {
    let caps = build_capabilities(cfg);
    let audio_ok = |codec: &str| {
        caps.receive_audio.is_empty()
            || caps.receive_audio.iter().any(|c| same_codec_family(&c.codec_name, codec))
    };
    let video_ok = |codec: &str| {
        caps.receive_video.is_empty()
            || caps.receive_video.iter().any(|c| same_codec_family(&c.codec_name, codec))
    };
    let data_ok = |data_type: &str| {
        caps.receive_data_types.is_empty() || caps.receive_data_types.iter().any(|t| t == data_type)
    };

    let mut negotiated =
        NegotiatedStreams { requests: Vec::new(), video: None, audio: None, data: None };
    for offer in offers {
        let audio = if negotiated.audio.is_none() {
            offer.audio.iter().find(|a| audio_ok(&a.codec_name)).cloned()
        } else {
            None
        };
        let video = if negotiated.video.is_none() {
            offer.video.iter().find(|v| video_ok(&v.codec_name))
        } else {
            None
        };
        let data = if negotiated.data.is_none() {
            offer.data.iter().find(|d| data_ok(&d.data_type_name)).cloned()
        } else {
            None
        };
        if audio.is_none() && video.is_none() && data.is_none() {
            continue;
        }

        let video_request = video.map(|v| {
            let res = v.resolution.unwrap_or(VideoResolution { width: 1280, height: 720 });
            negotiated.video = Some(NegotiatedVideoConfig {
                encoding_id: v.encoding_id,
                codec_name: v.codec_name.clone(),
                time_scale: v.time_scale.max(1),
                width: u32::try_from(res.width).unwrap_or(u32::MAX),
                height: u32::try_from(res.height).unwrap_or(u32::MAX),
                codec_config: v.codec_config.clone(),
                frame_rate: v.frame_rate,
                rotation: v.default_rotation,
                bitstream_format: v.bitstream_format,
                color: v.color,
            });
            VideoEncodingRequest {
                encoding_id: v.encoding_id,
                target_resolution: Some(res),
                max_frames_per_second: Some(Ratio {
                    antecedent: u64::from(cfg.max_fps),
                    consequent: 1,
                }),
            }
        });
        negotiated.requests.push(MediaStreamRequest {
            media_stream_id: offer.media_stream_id,
            audio_encoding_id: audio.as_ref().map(|a| a.encoding_id),
            video: video_request,
            data_encoding_id: data.as_ref().map(|d| d.encoding_id),
        });
        if audio.is_some() {
            negotiated.audio = audio;
        }
        if data.is_some() {
            negotiated.data = data;
        }
    }
    negotiated
}
