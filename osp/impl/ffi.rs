// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! `cxx` C++ FFI bridge shared data types and bidirectional Rust converters.

pub mod convert;

#[cxx::bridge(namespace = "openscreen::osp::ffi")]
pub mod bridge {
    #[derive(Debug, Copy, Clone, PartialEq, Eq)]
    pub enum FfiStreamRoute {
        ControlStream = 0,
        OrderedMediaStream = 1,
        PerFrameUnidirectional = 2,
    }

    #[derive(Debug, Copy, Clone, PartialEq, Eq)]
    pub enum FfiSessionMode {
        Presentation = 0,
        Remoting = 1,
        Mirroring = 2,
    }

    #[derive(Debug, Copy, Clone, PartialEq, Eq)]
    pub enum FfiMediaStreamKind {
        Audio = 0,
        Video = 1,
        Data = 2,
        DataPrefetch = 3,
    }

    #[derive(Debug, Copy, Clone, PartialEq, Eq)]
    pub enum FfiBitstreamFormat {
        Unknown = 0,
        AnnexB = 1,
        LengthPrefixed = 2,
    }

    #[derive(Debug, Copy, Clone, PartialEq, Eq)]
    pub enum FfiMediaErrorCode {
        UserAborted = 1,
        NetworkError = 2,
        DecodeError = 3,
        SourceNotSupported = 4,
        UnknownError = 5,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiByteBuf {
        pub bytes: Vec<u8>,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiRatio {
        pub antecedent: u64,
        pub consequent: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiResolution {
        pub width: u64,
        pub height: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiHdrFormat {
        pub transfer_function: String,
        pub has_hdr_metadata: bool,
        pub hdr_metadata: String,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiAudioCapability {
        pub codec_name: String,
        pub has_max_audio_channels: bool,
        pub max_audio_channels: u64,
        pub has_min_bit_rate: bool,
        pub min_bit_rate: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiVideoCapability {
        pub codec_name: String,
        pub has_max_resolution: bool,
        pub max_resolution: FfiResolution,
        pub has_max_frames_per_second: bool,
        pub max_frames_per_second: FfiRatio,
        pub has_color_gamut: bool,
        pub color_gamut: String,
        pub has_supports_scaling: bool,
        pub supports_scaling: bool,
        pub has_supports_rotation: bool,
        pub supports_rotation: bool,
        pub hdr_formats: Vec<FfiHdrFormat>,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiDisplayCapability {
        pub has_max_resolution: bool,
        pub max_resolution: FfiResolution,
        pub has_max_refresh_rate: bool,
        pub max_refresh_rate: FfiRatio,
        pub hdr_formats: Vec<FfiHdrFormat>,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiStreamingCapabilities {
        pub receive_audio: Vec<FfiAudioCapability>,
        pub receive_video: Vec<FfiVideoCapability>,
        pub receive_data_types: Vec<String>,
        pub has_display: bool,
        pub display: FfiDisplayCapability,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiChromaticity {
        pub x: u64,
        pub y: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiMasteringDisplay {
        pub red: FfiChromaticity,
        pub green: FfiChromaticity,
        pub blue: FfiChromaticity,
        pub white_point: FfiChromaticity,
        pub max_luminance: u64,
        pub min_luminance: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiContentLightLevel {
        pub max_content_light_level: u64,
        pub max_frame_average_light_level: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiColorInfo {
        pub has_color_primaries: bool,
        pub color_primaries: u64,
        pub has_transfer_characteristics: bool,
        pub transfer_characteristics: u64,
        pub has_matrix_coefficients: bool,
        pub matrix_coefficients: u64,
        pub has_full_range: bool,
        pub full_range: bool,
        pub has_mastering_display: bool,
        pub mastering_display: FfiMasteringDisplay,
        pub has_content_light_level: bool,
        pub content_light_level: FfiContentLightLevel,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiAudioEncodingConfig {
        pub encoding_id: u64,
        pub codec_name: String,
        pub time_scale: u64,
        pub has_default_duration: bool,
        pub default_duration: u64,
        pub codec_config: Vec<FfiByteBuf>,
        pub has_sample_rate: bool,
        pub sample_rate: u64,
        pub has_channel_count: bool,
        pub channel_count: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiVideoEncodingConfig {
        pub encoding_id: u64,
        pub codec_name: String,
        pub time_scale: u64,
        pub has_default_duration: bool,
        pub default_duration: u64,
        pub has_default_rotation: bool,
        pub default_rotation: u64,
        pub has_resolution: bool,
        pub resolution: FfiResolution,
        pub codec_config: Vec<FfiByteBuf>,
        pub has_frame_rate: bool,
        pub frame_rate: FfiRatio,
        pub has_bitstream_format: bool,
        pub bitstream_format: FfiBitstreamFormat,
        pub has_color: bool,
        pub color: FfiColorInfo,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiDataEncodingConfig {
        pub encoding_id: u64,
        pub data_type_name: String,
        pub time_scale: u64,
        pub has_default_duration: bool,
        pub default_duration: u64,
        pub has_resolution: bool,
        pub resolution: FfiResolution,
        pub has_rotation: bool,
        pub rotation: u64,
        pub has_max_frame_bytes: bool,
        pub max_frame_bytes: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiPlaybackControls {
        pub has_paused: bool,
        pub paused: bool,
        pub has_muted: bool,
        pub muted: bool,
        pub has_volume: bool,
        pub volume: f64,
        pub has_seek_seconds: bool,
        pub seek_seconds: f64,
        pub has_playback_rate: bool,
        pub playback_rate: f64,
        pub caption_text: String,
        pub has_presented_data_frame: bool,
        pub presented_data_frame: u64,
        pub has_force_sdr: bool,
        pub force_sdr: bool,
        pub has_target_buffer_us: bool,
        pub target_buffer_us: u64,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiRemotingOffer {
        pub audio: Vec<FfiAudioEncodingConfig>,
        pub video: Vec<FfiVideoEncodingConfig>,
        pub data: Vec<FfiDataEncodingConfig>,
        pub initial_controls: FfiPlaybackControls,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiRemotePlaybackState {
        pub has_position_seconds: bool,
        pub position_seconds: f64,
        pub has_duration_seconds: bool,
        pub duration_seconds: f64,
        pub has_paused: bool,
        pub paused: bool,
        pub has_seeking: bool,
        pub seeking: bool,
        pub has_stalled: bool,
        pub stalled: bool,
        pub has_ended: bool,
        pub ended: bool,
        pub has_volume: bool,
        pub volume: f64,
        pub has_muted: bool,
        pub muted: bool,
        pub has_playback_rate: bool,
        pub playback_rate: f64,
        pub has_error: bool,
        pub error_code: FfiMediaErrorCode,
        pub error_message: String,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiReceiverConfig {
        pub display_name: String,
        pub model_name: String,
        pub max_width: u32,
        pub max_height: u32,
        pub max_fps: u32,
        pub has_capabilities: bool,
        pub capabilities: FfiStreamingCapabilities,
        pub max_stream_buffer_bytes: usize,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiOutboundChunk {
        pub route: FfiStreamRoute,
        pub epoch_id: u64,
        pub media_kind: FfiMediaStreamKind,
        pub encoding_id: u64,
        pub sequence_number: u64,
        pub is_keyframe: bool,
        pub deadline_us: u64,
        pub bytes: Vec<u8>,
    }

    #[derive(Debug, Clone, Default)]
    pub struct FfiVideoFrameParams {
        pub start_time_ticks: u64,
        pub has_duration_ticks: bool,
        pub duration_ticks: u64,
        pub is_keyframe: bool,
        pub now_us: u64,
        pub mirroring_budget_us: u64,
    }
}

impl Default for bridge::FfiStreamRoute {
    fn default() -> Self {
        Self::ControlStream
    }
}

impl Default for bridge::FfiSessionMode {
    fn default() -> Self {
        Self::Remoting
    }
}

impl Default for bridge::FfiMediaStreamKind {
    fn default() -> Self {
        Self::Video
    }
}

impl Default for bridge::FfiBitstreamFormat {
    fn default() -> Self {
        Self::Unknown
    }
}

impl Default for bridge::FfiMediaErrorCode {
    fn default() -> Self {
        Self::UnknownError
    }
}
