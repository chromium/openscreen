// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C OSP `audio-frame`, `video-frame`, and `data-frame` messages and
//! receiver statistics.

use osp_cbor::{CborError, CborReader, CborWriter};

use crate::codec::{bytes, cbor_enum, cbor_messages, cbor_struct_codec, CborDecode, CborEncode};

cbor_enum! {
    pub enum StreamingBufferStatus {
        EnoughData = 0,
        InsufficientData = 1,
        TooMuchData = 2,
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ReceiverStatsAudio {
    pub encoding_id: u64,
    pub cumulative_received_duration_us: Option<u64>,
    pub cumulative_lost_duration_us: Option<u64>,
    pub cumulative_buffer_delay_us: Option<u64>,
    pub cumulative_decode_delay_us: Option<u64>,
    pub remote_buffer_status: Option<StreamingBufferStatus>,
}

cbor_struct_codec!(ReceiverStatsAudio {
    (default 0 => encoding_id = 0),
    (opt 1 => cumulative_received_duration_us),
    (opt 2 => cumulative_lost_duration_us),
    (opt 3 => cumulative_buffer_delay_us),
    (opt 4 => cumulative_decode_delay_us),
    (opt 5 => remote_buffer_status),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ReceiverStatsVideo {
    pub encoding_id: u64,
    pub cumulative_decoded_frames: Option<u64>,
    pub cumulative_lost_frames: Option<u64>,
    pub cumulative_buffer_delay_us: Option<u64>,
    pub cumulative_decode_delay_us: Option<u64>,
    pub remote_buffer_status: Option<StreamingBufferStatus>,
    /// Open Screen extension key `100`.
    pub keyframe_needed: Option<bool>,
    /// Open Screen extension key `101`.
    pub target_playout_delay_us: Option<u64>,
}

cbor_struct_codec!(ReceiverStatsVideo {
    (default 0 => encoding_id = 0),
    (opt 1 => cumulative_decoded_frames),
    (opt 2 => cumulative_lost_frames),
    (opt 3 => cumulative_buffer_delay_us),
    (opt 4 => cumulative_decode_delay_us),
    (opt 5 => remote_buffer_status),
    (opt 100 => keyframe_needed),
    (opt 101 => target_playout_delay_us),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct AudioFrame {
    pub encoding_id: u64,
    pub start_time: u64,
    pub payload: Vec<u8>,
    pub duration: Option<u64>,
}

impl CborEncode for AudioFrame {
    fn encode_cbor(&self, w: &mut CborWriter) {
        w.write_array_header(if self.duration.is_some() { 4 } else { 3 });
        w.write_uint(self.encoding_id);
        w.write_uint(self.start_time);
        w.write_bytes(&self.payload);
        if let Some(dur) = self.duration {
            w.write_map_header(1);
            w.write_uint(0);
            w.write_uint(dur);
        }
    }
}

impl CborDecode for AudioFrame {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError> {
        let array_len = r.read_array_header()?;
        if array_len < 3 {
            return Err(CborError::Malformed);
        }
        let encoding_id = r.read_uint()?;
        let start_time = r.read_uint()?;
        let payload = r.read_bytes()?;
        let mut duration = None;
        if array_len >= 4 {
            let map_len = r.read_map_header()?;
            for _ in 0..map_len {
                if r.read_uint()? == 0 {
                    // A repeated key keeps its last value, as in the decoders
                    // that the codec macros generate.
                    duration = Some(r.read_uint()?);
                } else {
                    r.skip_value()?;
                }
            }
            for _ in 4..array_len {
                r.skip_value()?;
            }
        }
        Ok(Self { encoding_id, start_time, payload, duration })
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct VideoFrame {
    pub encoding_id: u64,
    pub sequence_number: u64,
    pub depends_on: Vec<i64>,
    pub start_time: u64,
    pub duration: Option<u64>,
    pub payload: Vec<u8>,
    pub video_rotation: Option<u64>,
    /// Open Screen extension key `100`: per-frame dynamic HDR metadata as an
    /// ITU-T T.35 payload (for example SMPTE ST 2094-40 for HDR10+).
    pub hdr_dynamic_metadata: Option<Vec<u8>>,
}

cbor_struct_codec!(VideoFrame {
    (req 0 => encoding_id),
    (req 1 => sequence_number),
    (nonempty 2 => depends_on),
    (req 3 => start_time),
    (opt 4 => duration),
    (req 5 => payload, with bytes),
    (opt 6 => video_rotation),
    (opt 100 => hdr_dynamic_metadata, with bytes),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct DataFrame {
    pub encoding_id: u64,
    pub sequence_number: Option<u64>,
    pub start_time: Option<u64>,
    pub duration: Option<u64>,
    pub payload: Vec<u8>,
    /// Open Screen extension key `100`: per-frame display rotation for image
    /// data types using `video-rotation` code points. Overrides
    /// `DataEncodingOffer::rotation`; when both are omitted, receivers follow
    /// embedded image metadata such as EXIF orientation.
    pub rotation: Option<u64>,
}

cbor_struct_codec!(DataFrame {
    (req 0 => encoding_id),
    (opt 1 => sequence_number),
    (opt 2 => start_time),
    (opt 3 => duration),
    (req 4 => payload, with bytes),
    (opt 100 => rotation),
});

cbor_messages! {
    StreamingSessionReceiverStatsEvent => {
        (req 0 => streaming_session_id),
        (default 1 => system_time_us = 0),
        (nonempty 2 => audio),
        (nonempty 3 => video),
    },
    AudioFrame(wrap),
    VideoFrame(wrap),
    DataFrame(wrap),
}
