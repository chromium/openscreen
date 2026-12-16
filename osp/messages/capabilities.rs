// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C OSP `streaming-capabilities-*` messages and the Open Screen
//! display capability extension.

use crate::codec::{cbor_messages, cbor_struct_codec, format_name, wrapped_data_types};
use crate::common::{Ratio, VideoResolution};

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct VideoHdrFormat {
    pub transfer_function: String,
    pub hdr_metadata: Option<String>,
}

cbor_struct_codec!(VideoHdrFormat {
    (default 0 => transfer_function = String::new()),
    (opt 1 => hdr_metadata),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ReceiveAudioCapability {
    /// RFC 6381 / WebCodecs codec string (for example `"mp4a.40.2"` or
    /// `"opus"`), rather than a bare MIME type.
    pub codec_name: String,
    pub max_audio_channels: Option<u64>,
    pub min_bit_rate: Option<u64>,
}

cbor_struct_codec!(ReceiveAudioCapability {
    (default 0 => codec_name = String::new(), with format_name),
    (opt 1 => max_audio_channels),
    (opt 2 => min_bit_rate),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ReceiveVideoCapability {
    /// RFC 6381 / WebCodecs codec string (for example `"hvc1.2.4.L153.B0"` or
    /// `"dvh1.08.06"`), rather than a bare MIME type.
    pub codec_name: String,
    pub max_resolution: Option<VideoResolution>,
    pub max_frames_per_second: Option<Ratio>,
    pub color_gamut: Option<String>,
    pub supports_scaling: Option<bool>,
    pub supports_rotation: Option<bool>,
    pub hdr_formats: Vec<VideoHdrFormat>,
}

cbor_struct_codec!(ReceiveVideoCapability {
    (default 0 => codec_name = String::new(), with format_name),
    (opt 1 => max_resolution),
    (opt 2 => max_frames_per_second),
    (opt 6 => color_gamut),
    (opt 8 => supports_scaling),
    (opt 9 => supports_rotation),
    (nonempty 10 => hdr_formats),
});

/// Open Screen extension (`streaming-capabilities` key `100`): what the
/// attached display can show, as opposed to what the decoders accept.
///
/// `hdr_formats` reflects video-plane and panel HDR support. Receivers whose
/// UI or image compositor plane lacks HDR headroom should only advertise HDR
/// still image types in `receive_data_types` when the compositor can render
/// HDR stills; otherwise a sender should tone-map stills before sending them.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct DisplayCapability {
    pub max_resolution: Option<VideoResolution>,
    pub max_refresh_rate: Option<Ratio>,
    pub hdr_formats: Vec<VideoHdrFormat>,
}

cbor_struct_codec!(DisplayCapability {
    (opt 0 => max_resolution),
    (opt 1 => max_refresh_rate),
    (nonempty 2 => hdr_formats),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct StreamingCapabilities {
    pub receive_audio: Vec<ReceiveAudioCapability>,
    pub receive_video: Vec<ReceiveVideoCapability>,
    pub receive_data_types: Vec<String>,
    /// Open Screen extension key `100`.
    pub display: Option<DisplayCapability>,
}

cbor_struct_codec!(StreamingCapabilities {
    (default 0 => receive_audio = Vec::new()),
    (default 1 => receive_video = Vec::new()),
    (default 2 => receive_data_types = Vec::new(), with wrapped_data_types),
    (opt 100 => display),
});

cbor_messages! {
    StreamingCapabilitiesRequest => {
        (req 0 => request_id),
    },
    StreamingCapabilitiesResponse => {
        (req 0 => request_id),
        (req 1 => capabilities),
    },
}
