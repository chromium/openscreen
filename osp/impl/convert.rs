// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Pure-Rust <-> `cxx` FFI struct and enum conversions for `osp_ffi`.

use osp::messages::{
    AudioEncodingOffer, BitstreamFormat, ChangedTextTrack, Chromaticity, ColorInfo,
    ContentLightLevel, DataEncodingOffer, DisplayCapability, MasteringDisplay, MediaErrorCode,
    MediaStreamOffer, MediaTimelineRange, Ratio, ReceiveAudioCapability, ReceiveVideoCapability,
    RemotePlaybackControls, RemotePlaybackState, StreamingCapabilities, TextTrackCue,
    TextTrackMode, VideoEncodingOffer, VideoHdrFormat, VideoResolution,
};
use osp::session::{
    MediaStreamKind, OutboundMessage, PlaybackControlUpdate, SessionMode, StreamTarget,
};

use crate::bridge::{
    FfiAudioCapability, FfiAudioEncodingConfig, FfiBitstreamFormat, FfiByteBuf, FfiChromaticity,
    FfiColorInfo, FfiContentLightLevel, FfiDataEncodingConfig, FfiDisplayCapability, FfiHdrFormat,
    FfiMasteringDisplay, FfiMediaErrorCode, FfiMediaStreamKind, FfiOutboundChunk,
    FfiPlaybackControls, FfiRatio, FfiRemotePlaybackState, FfiRemotingOffer, FfiResolution,
    FfiSessionMode, FfiStreamRoute, FfiStreamingCapabilities, FfiVideoCapability,
};

pub fn map_media_kind(kind: MediaStreamKind) -> FfiMediaStreamKind {
    match kind {
        MediaStreamKind::Audio => FfiMediaStreamKind::Audio,
        MediaStreamKind::Video => FfiMediaStreamKind::Video,
        MediaStreamKind::Data => FfiMediaStreamKind::Data,
        MediaStreamKind::DataPrefetch => FfiMediaStreamKind::DataPrefetch,
    }
}

pub fn map_target(msg: OutboundMessage) -> FfiOutboundChunk {
    match msg.target {
        StreamTarget::ControlStream => FfiOutboundChunk {
            route: FfiStreamRoute::ControlStream,
            media_kind: FfiMediaStreamKind::Video,
            bytes: msg.bytes,
            ..Default::default()
        },
        StreamTarget::OrderedMediaStream { epoch_id, kind, encoding_id } => FfiOutboundChunk {
            route: FfiStreamRoute::OrderedMediaStream,
            epoch_id,
            media_kind: map_media_kind(kind),
            encoding_id,
            bytes: msg.bytes,
            ..Default::default()
        },
        StreamTarget::PerFrameUnidirectional { sequence_number, is_keyframe, deadline_us } => {
            FfiOutboundChunk {
                route: FfiStreamRoute::PerFrameUnidirectional,
                media_kind: FfiMediaStreamKind::Video,
                sequence_number,
                is_keyframe,
                deadline_us,
                bytes: msg.bytes,
                ..Default::default()
            }
        }
    }
}

pub fn map_mode(mode: SessionMode) -> FfiSessionMode {
    match mode {
        SessionMode::Presentation => FfiSessionMode::Presentation,
        SessionMode::Remoting => FfiSessionMode::Remoting,
        SessionMode::Mirroring => FfiSessionMode::Mirroring,
    }
}

pub fn map_bitstream_from_ffi(fmt: FfiBitstreamFormat) -> BitstreamFormat {
    match fmt {
        FfiBitstreamFormat::AnnexB => BitstreamFormat::AnnexB,
        FfiBitstreamFormat::LengthPrefixed => BitstreamFormat::LengthPrefixed,
        _ => BitstreamFormat::Unknown,
    }
}

pub fn map_bitstream_to_ffi(fmt: BitstreamFormat) -> FfiBitstreamFormat {
    match fmt {
        BitstreamFormat::AnnexB => FfiBitstreamFormat::AnnexB,
        BitstreamFormat::LengthPrefixed => FfiBitstreamFormat::LengthPrefixed,
        _ => FfiBitstreamFormat::Unknown,
    }
}

pub fn map_error_code_from_ffi(code: FfiMediaErrorCode) -> MediaErrorCode {
    match code {
        FfiMediaErrorCode::UserAborted => MediaErrorCode::UserAborted,
        FfiMediaErrorCode::NetworkError => MediaErrorCode::NetworkError,
        FfiMediaErrorCode::DecodeError => MediaErrorCode::DecodeError,
        FfiMediaErrorCode::SourceNotSupported => MediaErrorCode::SourceNotSupported,
        _ => MediaErrorCode::UnknownError,
    }
}

pub fn map_error_code_to_ffi(code: MediaErrorCode) -> FfiMediaErrorCode {
    match code {
        MediaErrorCode::UserAborted => FfiMediaErrorCode::UserAborted,
        MediaErrorCode::NetworkError => FfiMediaErrorCode::NetworkError,
        MediaErrorCode::DecodeError => FfiMediaErrorCode::DecodeError,
        MediaErrorCode::SourceNotSupported => FfiMediaErrorCode::SourceNotSupported,
        _ => FfiMediaErrorCode::UnknownError,
    }
}

fn hdr_format_from_ffi(h: FfiHdrFormat) -> VideoHdrFormat {
    VideoHdrFormat {
        transfer_function: h.transfer_function,
        hdr_metadata: h.has_hdr_metadata.then_some(h.hdr_metadata),
    }
}

fn hdr_format_to_ffi(h: VideoHdrFormat) -> FfiHdrFormat {
    let (has_hdr_metadata, hdr_metadata) = match h.hdr_metadata {
        Some(m) => (true, m),
        None => (false, String::new()),
    };
    FfiHdrFormat { transfer_function: h.transfer_function, has_hdr_metadata, hdr_metadata }
}

pub fn capabilities_from_ffi(c: FfiStreamingCapabilities) -> StreamingCapabilities {
    StreamingCapabilities {
        receive_audio: c
            .receive_audio
            .into_iter()
            .map(|a| ReceiveAudioCapability {
                codec_name: a.codec_name,
                max_audio_channels: a.has_max_audio_channels.then_some(a.max_audio_channels),
                min_bit_rate: a.has_min_bit_rate.then_some(a.min_bit_rate),
            })
            .collect(),
        receive_video: c
            .receive_video
            .into_iter()
            .map(|v| ReceiveVideoCapability {
                codec_name: v.codec_name,
                max_resolution: v.has_max_resolution.then_some(VideoResolution {
                    width: v.max_resolution.width,
                    height: v.max_resolution.height,
                }),
                max_frames_per_second: v.has_max_frames_per_second.then_some(Ratio {
                    antecedent: v.max_frames_per_second.antecedent,
                    consequent: v.max_frames_per_second.consequent,
                }),
                color_gamut: v.has_color_gamut.then_some(v.color_gamut),
                supports_scaling: v.has_supports_scaling.then_some(v.supports_scaling),
                supports_rotation: v.has_supports_rotation.then_some(v.supports_rotation),
                hdr_formats: v.hdr_formats.into_iter().map(hdr_format_from_ffi).collect(),
            })
            .collect(),
        receive_data_types: c.receive_data_types,
        display: c.has_display.then(|| DisplayCapability {
            max_resolution: c.display.has_max_resolution.then_some(VideoResolution {
                width: c.display.max_resolution.width,
                height: c.display.max_resolution.height,
            }),
            max_refresh_rate: c.display.has_max_refresh_rate.then_some(Ratio {
                antecedent: c.display.max_refresh_rate.antecedent,
                consequent: c.display.max_refresh_rate.consequent,
            }),
            hdr_formats: c.display.hdr_formats.into_iter().map(hdr_format_from_ffi).collect(),
        }),
    }
}

pub fn capabilities_to_ffi(c: StreamingCapabilities) -> FfiStreamingCapabilities {
    let (has_display, display) = match c.display {
        Some(d) => {
            let (has_max_resolution, max_resolution) = match d.max_resolution {
                Some(r) => (true, FfiResolution { width: r.width, height: r.height }),
                None => (false, FfiResolution::default()),
            };
            let (has_max_refresh_rate, max_refresh_rate) = match d.max_refresh_rate {
                Some(r) => (true, FfiRatio { antecedent: r.antecedent, consequent: r.consequent }),
                None => (false, FfiRatio::default()),
            };
            (
                true,
                FfiDisplayCapability {
                    has_max_resolution,
                    max_resolution,
                    has_max_refresh_rate,
                    max_refresh_rate,
                    hdr_formats: d.hdr_formats.into_iter().map(hdr_format_to_ffi).collect(),
                },
            )
        }
        None => (false, FfiDisplayCapability::default()),
    };

    FfiStreamingCapabilities {
        receive_audio: c
            .receive_audio
            .into_iter()
            .map(|a| FfiAudioCapability {
                codec_name: a.codec_name,
                has_max_audio_channels: a.max_audio_channels.is_some(),
                max_audio_channels: a.max_audio_channels.unwrap_or(0),
                has_min_bit_rate: a.min_bit_rate.is_some(),
                min_bit_rate: a.min_bit_rate.unwrap_or(0),
            })
            .collect(),
        receive_video: c
            .receive_video
            .into_iter()
            .map(|v| {
                let (has_max_resolution, max_resolution) = match v.max_resolution {
                    Some(r) => (true, FfiResolution { width: r.width, height: r.height }),
                    None => (false, FfiResolution::default()),
                };
                let (has_max_frames_per_second, max_frames_per_second) =
                    match v.max_frames_per_second {
                        Some(r) => {
                            (true, FfiRatio { antecedent: r.antecedent, consequent: r.consequent })
                        }
                        None => (false, FfiRatio::default()),
                    };
                let (has_color_gamut, color_gamut) = match v.color_gamut {
                    Some(g) => (true, g),
                    None => (false, String::new()),
                };
                FfiVideoCapability {
                    codec_name: v.codec_name,
                    has_max_resolution,
                    max_resolution,
                    has_max_frames_per_second,
                    max_frames_per_second,
                    has_color_gamut,
                    color_gamut,
                    has_supports_scaling: v.supports_scaling.is_some(),
                    supports_scaling: v.supports_scaling.unwrap_or(false),
                    has_supports_rotation: v.supports_rotation.is_some(),
                    supports_rotation: v.supports_rotation.unwrap_or(false),
                    hdr_formats: v.hdr_formats.into_iter().map(hdr_format_to_ffi).collect(),
                }
            })
            .collect(),
        receive_data_types: c.receive_data_types,
        has_display,
        display,
    }
}

pub fn color_from_ffi(c: FfiColorInfo) -> ColorInfo {
    ColorInfo {
        color_primaries: c.has_color_primaries.then_some(c.color_primaries),
        transfer_characteristics: c
            .has_transfer_characteristics
            .then_some(c.transfer_characteristics),
        matrix_coefficients: c.has_matrix_coefficients.then_some(c.matrix_coefficients),
        full_range: c.has_full_range.then_some(c.full_range),
        mastering_display: c.has_mastering_display.then_some(MasteringDisplay {
            red: Chromaticity { x: c.mastering_display.red.x, y: c.mastering_display.red.y },
            green: Chromaticity { x: c.mastering_display.green.x, y: c.mastering_display.green.y },
            blue: Chromaticity { x: c.mastering_display.blue.x, y: c.mastering_display.blue.y },
            white_point: Chromaticity {
                x: c.mastering_display.white_point.x,
                y: c.mastering_display.white_point.y,
            },
            max_luminance: c.mastering_display.max_luminance,
            min_luminance: c.mastering_display.min_luminance,
        }),
        content_light_level: c.has_content_light_level.then_some(ContentLightLevel {
            max_content_light_level: c.content_light_level.max_content_light_level,
            max_frame_average_light_level: c.content_light_level.max_frame_average_light_level,
        }),
    }
}

pub fn color_to_ffi(c: ColorInfo) -> FfiColorInfo {
    let (has_mastering_display, mastering_display) = match c.mastering_display {
        Some(m) => (
            true,
            FfiMasteringDisplay {
                red: FfiChromaticity { x: m.red.x, y: m.red.y },
                green: FfiChromaticity { x: m.green.x, y: m.green.y },
                blue: FfiChromaticity { x: m.blue.x, y: m.blue.y },
                white_point: FfiChromaticity { x: m.white_point.x, y: m.white_point.y },
                max_luminance: m.max_luminance,
                min_luminance: m.min_luminance,
            },
        ),
        None => (false, FfiMasteringDisplay::default()),
    };
    let (has_content_light_level, content_light_level) = match c.content_light_level {
        Some(cll) => (
            true,
            FfiContentLightLevel {
                max_content_light_level: cll.max_content_light_level,
                max_frame_average_light_level: cll.max_frame_average_light_level,
            },
        ),
        None => (false, FfiContentLightLevel::default()),
    };
    FfiColorInfo {
        has_color_primaries: c.color_primaries.is_some(),
        color_primaries: c.color_primaries.unwrap_or(0),
        has_transfer_characteristics: c.transfer_characteristics.is_some(),
        transfer_characteristics: c.transfer_characteristics.unwrap_or(0),
        has_matrix_coefficients: c.matrix_coefficients.is_some(),
        matrix_coefficients: c.matrix_coefficients.unwrap_or(0),
        has_full_range: c.full_range.is_some(),
        full_range: c.full_range.unwrap_or(false),
        has_mastering_display,
        mastering_display,
        has_content_light_level,
        content_light_level,
    }
}

pub fn controls_from_ffi(c: FfiPlaybackControls) -> RemotePlaybackControls {
    let changed_text_tracks = if c.caption_text.is_empty() {
        Vec::new()
    } else {
        vec![ChangedTextTrack {
            id: "cc-1".to_owned(),
            mode: TextTrackMode::Showing,
            added_cues: vec![TextTrackCue {
                id: "cue-1".to_owned(),
                range: MediaTimelineRange {
                    start: if c.has_seek_seconds { c.seek_seconds } else { 0.0 },
                    end: (if c.has_seek_seconds { c.seek_seconds } else { 0.0 }) + 5.0,
                },
                text: c.caption_text,
            }],
            removed_cue_ids: Vec::new(),
        }]
    };
    RemotePlaybackControls {
        paused: c.has_paused.then_some(c.paused),
        muted: c.has_muted.then_some(c.muted),
        volume: c.has_volume.then_some(c.volume),
        seek: c.has_seek_seconds.then_some(c.seek_seconds),
        playback_rate: c.has_playback_rate.then_some(c.playback_rate),
        changed_text_tracks,
        presented_data_frame: c.has_presented_data_frame.then_some(c.presented_data_frame),
        force_sdr: c.has_force_sdr.then_some(c.force_sdr),
        target_buffer_us: c.has_target_buffer_us.then_some(c.target_buffer_us),
        ..Default::default()
    }
}

pub fn control_update_to_ffi(u: PlaybackControlUpdate) -> FfiPlaybackControls {
    FfiPlaybackControls {
        has_paused: u.paused.is_some(),
        paused: u.paused.unwrap_or(false),
        has_muted: u.muted.is_some(),
        muted: u.muted.unwrap_or(false),
        has_volume: u.volume.is_some(),
        volume: u.volume.unwrap_or(1.0),
        has_seek_seconds: u.seek_seconds.is_some(),
        seek_seconds: u.seek_seconds.unwrap_or(0.0),
        has_playback_rate: u.playback_rate.is_some(),
        playback_rate: u.playback_rate.unwrap_or(1.0),
        caption_text: u.added_cues.last().map_or_else(String::new, |c| c.text.clone()),
        has_presented_data_frame: u.presented_data_frame.is_some(),
        presented_data_frame: u.presented_data_frame.unwrap_or(0),
        has_force_sdr: u.force_sdr.is_some(),
        force_sdr: u.force_sdr.unwrap_or(false),
        has_target_buffer_us: u.target_buffer_us.is_some(),
        target_buffer_us: u.target_buffer_us.unwrap_or(0),
    }
}

pub fn audio_offer_to_ffi(a: AudioEncodingOffer) -> FfiAudioEncodingConfig {
    FfiAudioEncodingConfig {
        encoding_id: a.encoding_id,
        codec_name: a.codec_name,
        time_scale: a.time_scale,
        has_default_duration: a.default_duration.is_some(),
        default_duration: a.default_duration.unwrap_or(0),
        codec_config: a.codec_config.into_iter().map(|bytes| FfiByteBuf { bytes }).collect(),
        has_sample_rate: a.sample_rate.is_some(),
        sample_rate: a.sample_rate.unwrap_or(0),
        has_channel_count: a.channel_count.is_some(),
        channel_count: a.channel_count.unwrap_or(0),
    }
}

pub fn data_offer_to_ffi(d: DataEncodingOffer) -> FfiDataEncodingConfig {
    let (has_resolution, resolution) = match d.resolution {
        Some(r) => (true, FfiResolution { width: r.width, height: r.height }),
        None => (false, FfiResolution::default()),
    };
    FfiDataEncodingConfig {
        encoding_id: d.encoding_id,
        data_type_name: d.data_type_name,
        time_scale: d.time_scale,
        has_default_duration: d.default_duration.is_some(),
        default_duration: d.default_duration.unwrap_or(0),
        has_resolution,
        resolution,
        has_rotation: d.rotation.is_some(),
        rotation: d.rotation.unwrap_or(0),
        has_max_frame_bytes: d.max_frame_bytes.is_some(),
        max_frame_bytes: d.max_frame_bytes.unwrap_or(0),
    }
}

pub fn offer_from_ffi(offer: FfiRemotingOffer) -> MediaStreamOffer {
    MediaStreamOffer {
        media_stream_id: 1,
        display_name: Some("Open Screen Rust Remoting".to_owned()),
        audio: offer
            .audio
            .into_iter()
            .map(|a| AudioEncodingOffer {
                encoding_id: a.encoding_id,
                codec_name: a.codec_name,
                time_scale: a.time_scale,
                default_duration: a.has_default_duration.then_some(a.default_duration),
                codec_config: a.codec_config.into_iter().map(|b| b.bytes).collect(),
                sample_rate: a.has_sample_rate.then_some(a.sample_rate),
                channel_count: a.has_channel_count.then_some(a.channel_count),
            })
            .collect(),
        video: offer
            .video
            .into_iter()
            .map(|v| VideoEncodingOffer {
                encoding_id: v.encoding_id,
                codec_name: v.codec_name,
                time_scale: v.time_scale,
                default_duration: v.has_default_duration.then_some(v.default_duration),
                default_rotation: v.has_default_rotation.then_some(v.default_rotation),
                resolution: v.has_resolution.then_some(VideoResolution {
                    width: v.resolution.width,
                    height: v.resolution.height,
                }),
                codec_config: v.codec_config.into_iter().map(|b| b.bytes).collect(),
                frame_rate: v.has_frame_rate.then_some(Ratio {
                    antecedent: v.frame_rate.antecedent,
                    consequent: v.frame_rate.consequent,
                }),
                bitstream_format: v
                    .has_bitstream_format
                    .then(|| map_bitstream_from_ffi(v.bitstream_format)),
                color: v.has_color.then(|| color_from_ffi(v.color)),
            })
            .collect(),
        data: offer
            .data
            .into_iter()
            .map(|d| DataEncodingOffer {
                encoding_id: d.encoding_id,
                data_type_name: d.data_type_name,
                time_scale: d.time_scale,
                default_duration: d.has_default_duration.then_some(d.default_duration),
                resolution: d.has_resolution.then_some(VideoResolution {
                    width: d.resolution.width,
                    height: d.resolution.height,
                }),
                rotation: d.has_rotation.then_some(d.rotation),
                max_frame_bytes: d.has_max_frame_bytes.then_some(d.max_frame_bytes),
            })
            .collect(),
    }
}

pub fn remote_state_to_ffi(st: RemotePlaybackState) -> FfiRemotePlaybackState {
    let (has_error, error_code, error_message) = match st.error {
        Some(err) => (true, map_error_code_to_ffi(err.code), err.message),
        None => (false, FfiMediaErrorCode::UnknownError, String::new()),
    };
    FfiRemotePlaybackState {
        has_position_seconds: st.position.is_some(),
        position_seconds: st.position.unwrap_or(0.0),
        has_duration_seconds: st.duration.is_some(),
        duration_seconds: st.duration.unwrap_or(0.0),
        has_paused: st.paused.is_some(),
        paused: st.paused.unwrap_or(false),
        has_seeking: st.seeking.is_some(),
        seeking: st.seeking.unwrap_or(false),
        has_stalled: st.stalled.is_some(),
        stalled: st.stalled.unwrap_or(false),
        has_ended: st.ended.is_some(),
        ended: st.ended.unwrap_or(false),
        has_volume: st.volume.is_some(),
        volume: st.volume.unwrap_or(1.0),
        has_muted: st.muted.is_some(),
        muted: st.muted.unwrap_or(false),
        has_playback_rate: st.playback_rate.is_some(),
        playback_rate: st.playback_rate.unwrap_or(1.0),
        has_error,
        error_code,
        error_message,
    }
}
