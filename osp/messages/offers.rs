// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C OSP `streaming-session-*` messages and media encoding offers,
//! including the Open Screen colour and codec setup extensions.

use osp_cbor::{CborError, CborReader, CborWriter};
use osp_varuint::MessageType;

use crate::codec::{
    cbor_array_codec, cbor_enum, cbor_struct_codec, decode_key0_map, vec_bytes, wrapped_u64,
    CborDecode, CborEncode,
};
use crate::common::{OspResult, Ratio, VideoResolution};
use crate::framing::OspMessage;

/// CIE 1931 xy chromaticity coordinate in units of 0.00002, as used by SMPTE
/// ST 2086 and the HEVC mastering display colour volume SEI.
#[derive(Debug, Copy, Clone, Default, PartialEq, Eq)]
pub struct Chromaticity {
    pub x: u64,
    pub y: u64,
}

cbor_array_codec!(Chromaticity[x, y]);

/// SMPTE ST 2086 mastering display colour volume.
#[derive(Debug, Copy, Clone, Default, PartialEq, Eq)]
pub struct MasteringDisplay {
    pub red: Chromaticity,
    pub green: Chromaticity,
    pub blue: Chromaticity,
    pub white_point: Chromaticity,
    /// Maximum display mastering luminance in units of 0.0001 cd/m^2.
    pub max_luminance: u64,
    /// Minimum display mastering luminance in units of 0.0001 cd/m^2.
    pub min_luminance: u64,
}

cbor_struct_codec!(MasteringDisplay {
    (default 0 => red = Chromaticity::default()),
    (default 1 => green = Chromaticity::default()),
    (default 2 => blue = Chromaticity::default()),
    (default 3 => white_point = Chromaticity::default()),
    (default 4 => max_luminance = 0),
    (default 5 => min_luminance = 0),
});

/// CTA-861.3 content light level information, in cd/m^2.
#[derive(Debug, Copy, Clone, Default, PartialEq, Eq)]
pub struct ContentLightLevel {
    pub max_content_light_level: u64,
    pub max_frame_average_light_level: u64,
}

cbor_struct_codec!(ContentLightLevel {
    (default 0 => max_content_light_level = 0),
    (default 1 => max_frame_average_light_level = 0),
});

/// Open Screen extension: colour description of a video encoding. Code points
/// follow ITU-T H.273 so they map directly onto codec VUI and platform decoder
/// APIs.
#[derive(Debug, Copy, Clone, Default, PartialEq, Eq)]
pub struct ColorInfo {
    /// H.273 `ColourPrimaries` (for example 1 = BT.709, 9 = BT.2020).
    pub color_primaries: Option<u64>,
    /// H.273 `TransferCharacteristics` (for example 16 = PQ, 18 = HLG).
    pub transfer_characteristics: Option<u64>,
    /// H.273 `MatrixCoefficients` (for example 9 = BT.2020 non-constant).
    pub matrix_coefficients: Option<u64>,
    /// H.273 `VideoFullRangeFlag`.
    pub full_range: Option<bool>,
    pub mastering_display: Option<MasteringDisplay>,
    pub content_light_level: Option<ContentLightLevel>,
}

cbor_struct_codec!(ColorInfo {
    (opt 0 => color_primaries),
    (opt 1 => transfer_characteristics),
    (opt 2 => matrix_coefficients),
    (opt 3 => full_range),
    (opt 4 => mastering_display),
    (opt 5 => content_light_level),
});

cbor_enum! {
    /// Open Screen extension: how coded video access units are delimited in
    /// frame payloads. Omit for codecs with a single standard framing (such as
    /// AV1 or VP9).
    pub enum BitstreamFormat {
        /// Unrecognized wire value from a newer peer.
        Unknown = 0,
        /// Start-code delimited NAL units (H.264 and H.265 Annex B).
        AnnexB = 1,
        /// Four-byte length-prefixed NAL units, as stored in ISO BMFF (`avcC`
        /// and `hvcC`).
        LengthPrefixed = 2,
    } fallback Unknown
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct AudioEncodingOffer {
    pub encoding_id: u64,
    /// RFC 6381 / WebCodecs codec string (for example `"mp4a.40.2"` or
    /// `"opus"`), rather than a bare MIME type.
    pub codec_name: String,
    pub time_scale: u64,
    pub default_duration: Option<u64>,
    /// Open Screen extension key `100`: codec setup buffers in decoder order
    /// (for example the AAC `AudioSpecificConfig`, or the three Opus header
    /// buffers).
    pub codec_config: Vec<Vec<u8>>,
    /// Open Screen extension key `101`: output sample rate in Hz. Separate
    /// from `time_scale` because frame timestamps may use a fixed clock such
    /// as `1_000_000` (microseconds) or Opus's 48 kHz timestamp clock.
    pub sample_rate: Option<u64>,
    /// Open Screen extension key `102`: output channel count.
    pub channel_count: Option<u64>,
}

cbor_struct_codec!(AudioEncodingOffer {
    (default 0 => encoding_id = 0),
    (default 1 => codec_name = String::new()),
    (default 2 => time_scale = 0),
    (opt 3 => default_duration),
    (nonempty 100 => codec_config, with vec_bytes),
    (opt 101 => sample_rate),
    (opt 102 => channel_count),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct VideoEncodingOffer {
    pub encoding_id: u64,
    /// RFC 6381 / WebCodecs codec string (for example `"hvc1.2.4.L153.B0"` or
    /// `"dvh1.08.06"`), rather than a bare MIME type.
    pub codec_name: String,
    pub time_scale: u64,
    pub default_duration: Option<u64>,
    pub default_rotation: Option<u64>,
    /// Open Screen extension key `100`: initial coded video dimensions.
    pub resolution: Option<VideoResolution>,
    /// Open Screen extension key `101`: codec setup buffers in decoder order
    /// (for example VPS, SPS, and PPS).
    pub codec_config: Vec<Vec<u8>>,
    /// Open Screen extension key `102`: nominal frame rate.
    pub frame_rate: Option<Ratio>,
    /// Open Screen extension key `103`.
    pub bitstream_format: Option<BitstreamFormat>,
    /// Open Screen extension key `104`.
    pub color: Option<ColorInfo>,
}

cbor_struct_codec!(VideoEncodingOffer {
    (default 0 => encoding_id = 0),
    (default 1 => codec_name = String::new()),
    (default 2 => time_scale = 0),
    (opt 3 => default_duration),
    (opt 4 => default_rotation),
    (opt 100 => resolution),
    (nonempty 101 => codec_config, with vec_bytes),
    (opt 102 => frame_rate),
    (opt 103 => bitstream_format),
    (opt 104 => color),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct DataEncodingOffer {
    pub encoding_id: u64,
    pub data_type_name: String,
    pub time_scale: u64,
    pub default_duration: Option<u64>,
    /// Open Screen extension key `100`: pixel dimensions for image data types.
    pub resolution: Option<VideoResolution>,
    /// Open Screen extension key `101`: display rotation for image data types,
    /// using `video-rotation` code points.
    pub rotation: Option<u64>,
    /// Open Screen extension key `102`: upper bound on the size of a single
    /// data frame payload in bytes, so receivers can size reassembly buffers.
    pub max_frame_bytes: Option<u64>,
}

cbor_struct_codec!(DataEncodingOffer {
    (default 0 => encoding_id = 0),
    (default 1 => data_type_name = String::new()),
    (default 2 => time_scale = 0),
    (opt 3 => default_duration),
    (opt 100 => resolution),
    (opt 101 => rotation),
    (opt 102 => max_frame_bytes),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct MediaStreamOffer {
    pub media_stream_id: u64,
    pub display_name: Option<String>,
    pub audio: Vec<AudioEncodingOffer>,
    pub video: Vec<VideoEncodingOffer>,
    pub data: Vec<DataEncodingOffer>,
}

cbor_struct_codec!(MediaStreamOffer {
    (default 0 => media_stream_id = 0),
    (opt 1 => display_name),
    (nonempty 2 => audio),
    (nonempty 3 => video),
    (nonempty 4 => data),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct VideoEncodingRequest {
    pub encoding_id: u64,
    pub target_resolution: Option<VideoResolution>,
    pub max_frames_per_second: Option<Ratio>,
}

cbor_struct_codec!(VideoEncodingRequest {
    (default 0 => encoding_id = 0),
    (opt 1 => target_resolution),
    (opt 2 => max_frames_per_second),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct MediaStreamRequest {
    pub media_stream_id: u64,
    pub audio_encoding_id: Option<u64>,
    pub video: Option<VideoEncodingRequest>,
    pub data_encoding_id: Option<u64>,
}

cbor_struct_codec!(MediaStreamRequest {
    (default 0 => media_stream_id = 0),
    (opt 1 => audio_encoding_id, with wrapped_u64),
    (opt 2 => video),
    (opt 3 => data_encoding_id, with wrapped_u64),
});

#[derive(Copy, Clone, PartialEq, Eq)]
enum RequestIdKey {
    Expect,
    Ignore,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct StreamingSessionStartParams {
    pub streaming_session_id: u64,
    pub stream_offers: Vec<MediaStreamOffer>,
    pub desired_stats_interval_us: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StreamingSessionStartResponseParams {
    pub result: OspResult,
    pub stream_requests: Vec<MediaStreamRequest>,
    pub desired_stats_interval_us: u64,
}

/// Parameters shared between `streaming-session-start-request` (spliced after
/// `request-id` key `0`) and `remote-playback-start-request`'s `remoting` field
/// (standalone map with keys `1..=3`). Repeated keys keep their last value.
impl StreamingSessionStartParams {
    fn encode_fields(&self, w: &mut CborWriter) {
        w.write_uint(1);
        self.streaming_session_id.encode_cbor(w);
        w.write_uint(2);
        self.stream_offers.encode_cbor(w);
        w.write_uint(3);
        self.desired_stats_interval_us.encode_cbor(w);
    }

    fn decode_entries(
        entries: usize,
        request_id_key: RequestIdKey,
        r: &mut CborReader<'_>,
    ) -> Result<(Option<u64>, Self), CborError> {
        let mut req_id = None;
        let mut sid = None;
        let mut stream_offers = Vec::new();
        let mut desired_stats_interval_us = 0;
        for _ in 0..entries {
            match r.read_uint()? {
                0 if request_id_key == RequestIdKey::Expect => req_id = Some(r.read_uint()?),
                1 => sid = Some(r.read_uint()?),
                2 => stream_offers = Vec::decode_cbor(r)?,
                3 => desired_stats_interval_us = r.read_uint()?,
                _ => r.skip_value()?,
            }
        }
        Ok((
            req_id,
            Self {
                streaming_session_id: sid.ok_or(CborError::Malformed)?,
                stream_offers,
                desired_stats_interval_us,
            },
        ))
    }
}

impl CborEncode for StreamingSessionStartParams {
    fn encode_cbor(&self, w: &mut CborWriter) {
        w.write_map_header(3);
        self.encode_fields(w);
    }
}

impl CborDecode for StreamingSessionStartParams {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError> {
        let n = r.read_map_header()?;
        Self::decode_entries(n, RequestIdKey::Ignore, r).map(|(_, params)| params)
    }
}

/// Parameters shared between `streaming-session-start-response` (spliced after
/// `request-id` key `0`) and `remote-playback-start-response`'s `remoting`
/// field (standalone map with keys `1..=3`). Repeated keys keep their last
/// value.
impl StreamingSessionStartResponseParams {
    fn encode_fields(&self, w: &mut CborWriter) {
        w.write_uint(1);
        self.result.encode_cbor(w);
        w.write_uint(2);
        self.stream_requests.encode_cbor(w);
        w.write_uint(3);
        self.desired_stats_interval_us.encode_cbor(w);
    }

    fn decode_entries(
        entries: usize,
        request_id_key: RequestIdKey,
        r: &mut CborReader<'_>,
    ) -> Result<(Option<u64>, Self), CborError> {
        let mut req_id = None;
        let mut result = None;
        let mut stream_requests = Vec::new();
        let mut desired_stats_interval_us = 0;
        for _ in 0..entries {
            match r.read_uint()? {
                0 if request_id_key == RequestIdKey::Expect => req_id = Some(r.read_uint()?),
                1 => result = Some(OspResult::decode_cbor(r)?),
                2 => stream_requests = Vec::decode_cbor(r)?,
                3 => desired_stats_interval_us = r.read_uint()?,
                _ => r.skip_value()?,
            }
        }
        Ok((
            req_id,
            Self {
                result: result.ok_or(CborError::Malformed)?,
                stream_requests,
                desired_stats_interval_us,
            },
        ))
    }
}

impl CborEncode for StreamingSessionStartResponseParams {
    fn encode_cbor(&self, w: &mut CborWriter) {
        w.write_map_header(3);
        self.encode_fields(w);
    }
}

impl CborDecode for StreamingSessionStartResponseParams {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError> {
        let n = r.read_map_header()?;
        Self::decode_entries(n, RequestIdKey::Ignore, r).map(|(_, params)| params)
    }
}

pub(super) fn encode(msg: &OspMessage, w: &mut CborWriter) -> Result<(), CborError> {
    match msg {
        OspMessage::StreamingSessionStartRequest { request_id, params } => {
            w.write_map_header(4);
            w.write_uint(0);
            w.write_uint(*request_id);
            params.encode_fields(w);
            Ok(())
        }
        OspMessage::StreamingSessionStartResponse { request_id, params } => {
            w.write_map_header(4);
            w.write_uint(0);
            w.write_uint(*request_id);
            params.encode_fields(w);
            Ok(())
        }
        OspMessage::StreamingSessionTerminateRequest { request_id, streaming_session_id } => {
            w.write_map_header(2);
            w.write_uint(0);
            w.write_uint(*request_id);
            w.write_uint(1);
            w.write_uint(*streaming_session_id);
            Ok(())
        }
        OspMessage::StreamingSessionTerminateResponse { request_id } => {
            w.write_map_header(1);
            w.write_uint(0);
            w.write_uint(*request_id);
            Ok(())
        }
        _ => Err(CborError::Malformed),
    }
}

pub(super) fn decode(
    msg_type: MessageType,
    r: &mut CborReader<'_>,
) -> Result<OspMessage, CborError> {
    match msg_type {
        MessageType::StreamingSessionStartRequest => {
            let n = r.read_map_header()?;
            let (req_id, params) =
                StreamingSessionStartParams::decode_entries(n, RequestIdKey::Expect, r)?;
            Ok(OspMessage::StreamingSessionStartRequest {
                request_id: req_id.ok_or(CborError::Malformed)?,
                params,
            })
        }
        MessageType::StreamingSessionStartResponse => {
            let n = r.read_map_header()?;
            let (req_id, params) =
                StreamingSessionStartResponseParams::decode_entries(n, RequestIdKey::Expect, r)?;
            Ok(OspMessage::StreamingSessionStartResponse {
                request_id: req_id.ok_or(CborError::Malformed)?,
                params,
            })
        }
        MessageType::StreamingSessionTerminateRequest => {
            let n = r.read_map_header()?;
            let (mut req_id, mut sid) = (None, None);
            for _ in 0..n {
                match r.read_uint()? {
                    0 => req_id = Some(r.read_uint()?),
                    1 => sid = Some(r.read_uint()?),
                    _ => r.skip_value()?,
                }
            }
            Ok(OspMessage::StreamingSessionTerminateRequest {
                request_id: req_id.ok_or(CborError::Malformed)?,
                streaming_session_id: sid.ok_or(CborError::Malformed)?,
            })
        }
        MessageType::StreamingSessionTerminateResponse => decode_key0_map(r, CborReader::read_uint)
            .map(|request_id| OspMessage::StreamingSessionTerminateResponse { request_id }),
        _ => Err(CborError::Malformed),
    }
}
