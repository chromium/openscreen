// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C OSP `presentation-*` messages.

use osp_cbor::{CborError, CborReader, CborWriter, MajorType};

use crate::codec::{cbor_enum, cbor_messages, write_empty_array, CborDecode, CborEncode};

cbor_enum! {
    pub enum UrlAvailability {
        Available = 0,
        Unavailable = 1,
        Invalid = 10,
    }
}

/// Payload of a `presentation-connection-message`, which the CDDL defines as
/// `bytes / text`. The two stay distinct so that a receiver can deliver a
/// binary message as binary.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ConnectionMessage {
    Text(String),
    Bytes(Vec<u8>),
}

impl CborEncode for ConnectionMessage {
    fn encode_cbor(&self, w: &mut CborWriter) {
        match self {
            Self::Text(text) => w.write_str(text),
            Self::Bytes(bytes) => w.write_bytes(bytes),
        }
    }
}

impl CborDecode for ConnectionMessage {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError> {
        if r.peek_major()? == MajorType::Bytes {
            r.read_bytes().map(Self::Bytes)
        } else {
            r.read_str().map(Self::Text)
        }
    }
}

cbor_messages! {
    PresentationUrlAvailabilityRequest => {
        (req 0 => request_id),
        (default 1 => urls = Vec::new()),
        (default 2 => watch_duration_us = 0),
        (default 3 => watch_id = 0),
    },
    PresentationUrlAvailabilityResponse => {
        (req 0 => request_id),
        (default 1 => availabilities = Vec::new()),
    },
    PresentationStartRequest => {
        (req 0 => request_id),
        (req 1 => presentation_id),
        (req 2 => url),
        (emit 3 => write_empty_array),
    },
    PresentationStartResponse => {
        (req 0 => request_id),
        (req 1 => result),
        (default 2 => connection_id = 0),
    },
    PresentationConnectionMessage => {
        (req 0 => connection_id),
        (req 1 => message),
    },
    PresentationTerminationRequest => {
        (req 0 => request_id),
        (req 1 => presentation_id),
        (default 2 => reason = 1),
    },
    PresentationTerminationResponse => {
        (req 0 => request_id),
        (req 1 => result),
    },
}
