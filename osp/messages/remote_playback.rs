// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C OSP `remote-playback-*` messages, controls, and state.

use crate::codec::{cbor_array_codec, cbor_enum, cbor_messages, cbor_struct_codec};
use crate::common::{MediaTimelineRange, VideoResolution};

#[derive(Debug, Clone, Default, PartialEq)]
pub struct TextTrackCue {
    pub id: String,
    pub range: MediaTimelineRange,
    pub text: String,
}

cbor_struct_codec!(TextTrackCue {
    (default 0 => id = String::new()),
    (default 1 => range = MediaTimelineRange::default()),
    (default 2 => text = String::new()),
});

cbor_enum! {
    pub enum TextTrackMode {
        Disabled = 1,
        Showing = 2,
        Hidden = 3,
    }
}

#[derive(Debug, Clone, PartialEq)]
pub struct ChangedTextTrack {
    pub id: String,
    pub mode: TextTrackMode,
    pub added_cues: Vec<TextTrackCue>,
    pub removed_cue_ids: Vec<String>,
}

cbor_struct_codec!(ChangedTextTrack {
    (default 0 => id = String::new()),
    (default 1 => mode = TextTrackMode::Showing),
    (nonempty 2 => added_cues),
    (nonempty 3 => removed_cue_ids),
});

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct RemotePlaybackSource {
    pub url: String,
    pub extended_mime_type: String,
}

cbor_struct_codec!(RemotePlaybackSource {
    (req 0 => url),
    (req 1 => extended_mime_type),
});

#[derive(Debug, Clone, Default, PartialEq)]
pub struct RemotePlaybackControls {
    pub source: Option<RemotePlaybackSource>,
    pub paused: Option<bool>,
    pub muted: Option<bool>,
    pub volume: Option<f64>,
    pub seek: Option<f64>,
    pub fast_seek: Option<f64>,
    pub playback_rate: Option<f64>,
    pub changed_text_tracks: Vec<ChangedTextTrack>,
    /// Open Screen extension key `100`: sequence number of the `data-frame` to
    /// show. Other data frames stay buffered so a sender can prefetch
    /// neighbouring images and switch between them without resending.
    pub presented_data_frame: Option<u64>,
    /// Open Screen extension key `101`: when true, the receiver tone-maps HDR
    /// content to SDR before display.
    pub force_sdr: Option<bool>,
    /// Open Screen extension key `102`: target amount of media the receiver
    /// should buffer ahead of playback, in microseconds.
    pub target_buffer_us: Option<u64>,
}

cbor_struct_codec!(RemotePlaybackControls {
    (opt 0 => source),
    (opt 3 => paused),
    (opt 4 => muted),
    (opt 5 => volume),
    (opt 6 => seek),
    (opt 7 => fast_seek),
    (opt 8 => playback_rate),
    (nonempty 13 => changed_text_tracks),
    (opt 100 => presented_data_frame),
    (opt 101 => force_sdr),
    (opt 102 => target_buffer_us),
});

cbor_enum! {
    pub enum MediaErrorCode {
        UserAborted = 1,
        NetworkError = 2,
        DecodeError = 3,
        SourceNotSupported = 4,
        UnknownError = 5,
    } fallback UnknownError
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MediaError {
    pub code: MediaErrorCode,
    pub message: String,
}

cbor_array_codec!(MediaError[code, message]);

#[derive(Debug, Clone, Default, PartialEq)]
pub struct RemotePlaybackState {
    pub error: Option<MediaError>,
    pub duration: Option<f64>,
    pub buffered_time_ranges: Vec<MediaTimelineRange>,
    pub position: Option<f64>,
    pub playback_rate: Option<f64>,
    pub paused: Option<bool>,
    pub seeking: Option<bool>,
    pub stalled: Option<bool>,
    pub ended: Option<bool>,
    pub volume: Option<f64>,
    pub muted: Option<bool>,
    pub resolution: Option<VideoResolution>,
}

cbor_struct_codec!(RemotePlaybackState {
    (opt 4 => error),
    (opt 6 => duration),
    (nonempty 7 => buffered_time_ranges),
    (opt 10 => position),
    (opt 11 => playback_rate),
    (opt 12 => paused),
    (opt 13 => seeking),
    (opt 14 => stalled),
    (opt 15 => ended),
    (opt 16 => volume),
    (opt 17 => muted),
    (opt 18 => resolution),
});

cbor_messages! {
    RemotePlaybackStartRequest => {
        (req 0 => request_id),
        (req 1 => remote_playback_id),
        (nonempty 2 => sources),
        (opt 5 => controls),
        (opt 6 => remoting),
    },
    RemotePlaybackStartResponse => {
        (req 0 => request_id),
        (opt 1 => state),
        (opt 2 => remoting),
    },
    RemotePlaybackModifyRequest => {
        (req 0 => request_id),
        (req 1 => remote_playback_id),
        (req 2 => controls),
    },
    RemotePlaybackModifyResponse => {
        (req 0 => request_id),
        (req 1 => result),
        (opt 2 => state),
    },
    RemotePlaybackStateEvent => {
        (req 0 => remote_playback_id),
        (req 1 => state),
    },
    RemotePlaybackTerminationRequest => {
        (req 0 => request_id),
        (req 1 => remote_playback_id),
        (default 2 => reason = 11),
    },
    RemotePlaybackTerminationResponse => {
        (req 0 => request_id),
        (req 1 => result),
    },
}
