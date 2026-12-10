// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C OSP `agent-info` and SPAKE2 authentication messages.

use crate::codec::{bytes, cbor_enum, cbor_messages, cbor_struct_codec, MAX_PREALLOCATED_ITEMS};
use osp_cbor::{CborError, CborReader};

cbor_enum! {
    pub enum AgentCapability {
        ReceiveAudio = 1,
        ReceiveVideo = 2,
        ReceivePresentation = 3,
        ControlPresentation = 4,
        ReceiveRemotePlayback = 5,
        ControlRemotePlayback = 6,
        ReceiveStreaming = 7,
        SendStreaming = 8,
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct AgentInfo {
    pub display_name: String,
    pub model_name: String,
    pub capabilities: Vec<AgentCapability>,
    pub state_token: String,
    pub locales: Vec<String>,
}

fn decode_capabilities(r: &mut CborReader<'_>) -> Result<Vec<AgentCapability>, CborError> {
    let len = r.read_array_header()?;
    let mut caps = Vec::with_capacity(len.min(MAX_PREALLOCATED_ITEMS));
    for _ in 0..len {
        if let Ok(cap) = AgentCapability::from_u64(r.read_uint()?) {
            caps.push(cap);
        }
    }
    Ok(caps)
}

cbor_struct_codec!(AgentInfo {
    (default 0 => display_name = String::new()),
    (default 1 => model_name = String::new()),
    (default 2 => capabilities = Vec::new(), dec decode_capabilities),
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
