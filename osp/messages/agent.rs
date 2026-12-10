// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C OSP `agent-info` and SPAKE2 authentication messages.

use bitflags::bitflags;

use crate::codec::{bytes, cbor_enum, cbor_messages, cbor_struct_codec, CborDecode, CborEncode};
use osp_cbor::{CborError, CborReader, CborWriter};

bitflags! {
    /// Set of W3C OSP `agent-capability` flags advertised in `agent-info`.
    ///
    /// Stored as a compact bitset rather than a `Vec` so decoding does not
    /// allocate and repeated wire entries cannot inflate memory usage.
    #[derive(Debug, Copy, Clone, Default, PartialEq, Eq, Hash)]
    #[must_use]
    pub struct AgentCapabilities: u8 {
        const RECEIVE_AUDIO = 1 << 0;
        const RECEIVE_VIDEO = 1 << 1;
        const RECEIVE_PRESENTATION = 1 << 2;
        const CONTROL_PRESENTATION = 1 << 3;
        const RECEIVE_REMOTE_PLAYBACK = 1 << 4;
        const CONTROL_REMOTE_PLAYBACK = 1 << 5;
        const RECEIVE_STREAMING = 1 << 6;
        const SEND_STREAMING = 1 << 7;
    }
}

impl AgentCapabilities {
    const WIRE_FLAGS: [(u64, Self); 8] = [
        (1, Self::RECEIVE_AUDIO),
        (2, Self::RECEIVE_VIDEO),
        (3, Self::RECEIVE_PRESENTATION),
        (4, Self::CONTROL_PRESENTATION),
        (5, Self::RECEIVE_REMOTE_PLAYBACK),
        (6, Self::CONTROL_REMOTE_PLAYBACK),
        (7, Self::RECEIVE_STREAMING),
        (8, Self::SEND_STREAMING),
    ];
}

impl CborEncode for AgentCapabilities {
    fn encode_cbor(&self, w: &mut CborWriter) {
        let count = Self::WIRE_FLAGS.iter().filter(|(_, flag)| self.contains(*flag)).count();
        w.write_array_header(count);
        for &(wire, flag) in &Self::WIRE_FLAGS {
            if self.contains(flag) {
                w.write_uint(wire);
            }
        }
    }
}

impl CborDecode for AgentCapabilities {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError> {
        let len = r.read_array_header()?;
        let mut caps = Self::empty();
        for _ in 0..len {
            let value = r.read_uint()?;
            if let Some(&(_, flag)) = Self::WIRE_FLAGS.iter().find(|&&(wire, _)| wire == value) {
                caps.insert(flag);
            }
        }
        Ok(caps)
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct AgentInfo {
    pub display_name: String,
    pub model_name: String,
    pub capabilities: AgentCapabilities,
    pub state_token: String,
    pub locales: Vec<String>,
}

cbor_struct_codec!(AgentInfo {
    (default 0 => display_name = String::new()),
    (default 1 => model_name = String::new()),
    (default 2 => capabilities = AgentCapabilities::empty()),
    (default 3 => state_token = String::new()),
    (default 4 => locales = Vec::new()),
});

cbor_enum! {
    pub enum AuthSpake2PskStatus {
        PskNeedsPresentation = 0,
        PskShown = 1,
        PskInput = 2,
    }
}

cbor_enum! {
    pub enum AuthStatusResult {
        Authenticated = 0,
        UnknownError = 1,
        Timeout = 2,
        SecretUnknown = 3,
        ValidationTookTooLong = 4,
        ProofInvalid = 5,
    }
}

/// Wire key `0` in `AuthSpake2Handshake` is an optional single-entry `{0:
/// token}` map that is always emitted as `{}` when absent.
mod initiation_token {
    use osp_cbor::{CborError, CborReader, CborWriter};

    pub(super) fn encode(val: &Option<String>, w: &mut CborWriter) {
        if let Some(tok) = val {
            w.write_map_header(1);
            w.write_uint(0);
            w.write_str(tok);
        } else {
            w.write_map_header(0);
        }
    }

    pub(super) fn decode(r: &mut CborReader<'_>) -> Result<Option<String>, CborError> {
        let len = r.read_map_header()?;
        let mut token = None;
        for _ in 0..len {
            if r.read_uint()? == 0 {
                // A repeated key keeps its last value, as in the decoders that
                // the codec macros generate.
                token = Some(r.read_str()?);
            } else {
                r.skip_value()?;
            }
        }
        Ok(token)
    }
}

cbor_messages! {
    AgentInfoRequest => {
        (req 0 => request_id),
    },
    AgentInfoResponse => {
        (req 0 => request_id),
        (req 1 => agent_info),
    },
    AuthSpake2Handshake => {
        (default 0 => initiation_token = None, with initiation_token),
        (req 1 => psk_status),
        (req 2 => public_value, with bytes),
    },
    AuthSpake2Confirmation => {
        (req 0 => confirmation_value, with bytes),
    },
    AuthStatus => {
        (req 0 => result),
    },
}
