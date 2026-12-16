// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! RFC 9000 Section 16 variable-length integer (`VarUint`) framing and W3C OSP
//! message type keys.

#![forbid(unsafe_code)]

use std::error::Error;
use std::fmt;

/// Maximum 62-bit QUIC variable-length integer (`2^62 - 1`).
pub const MAX_VARUINT: u64 = (1_u64 << 62) - 1;

/// Errors returned while encoding or decoding an RFC 9000 `VarUint` or OSP
/// `MessageType`.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub enum VarUintError {
    /// Input slice ended before all bytes of the variable-length integer
    /// arrived.
    Incomplete,
    /// Value exceeds `2^62 - 1`.
    Overflow,
    /// Unknown W3C Open Screen Protocol message type key.
    UnknownMessageType(u64),
}

impl fmt::Display for VarUintError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Incomplete => f.write_str("incomplete varuint input"),
            Self::Overflow => f.write_str("varuint exceeds 2^62 - 1"),
            Self::UnknownMessageType(v) => write!(f, "unknown OSP message type: {v}"),
        }
    }
}

impl Error for VarUintError {}

macro_rules! declare_message_type {
    ($($name:ident = $value:literal,)+) => {
        /// W3C Open Screen Protocol CBOR message type keys
        /// (`osp/osp_messages.cddl`).
        #[derive(Debug, Copy, Clone, PartialEq, Eq, Hash)]
        #[repr(u64)]
        #[non_exhaustive]
        pub enum MessageType {
            $($name = $value,)+
        }

        impl TryFrom<u64> for MessageType {
            type Error = VarUintError;

            fn try_from(value: u64) -> Result<Self, Self::Error> {
                match value {
                    $($value => Ok(Self::$name),)+
                    other => Err(VarUintError::UnknownMessageType(other)),
                }
            }
        }
    };
}

declare_message_type! {
    AgentInfoRequest = 10,
    AgentInfoResponse = 11,
    AgentStatusRequest = 12,
    AgentStatusResponse = 13,
    PresentationUrlAvailabilityRequest = 14,
    PresentationUrlAvailabilityResponse = 15,
    PresentationConnectionMessage = 16,
    RemotePlaybackAvailabilityRequest = 17,
    RemotePlaybackAvailabilityResponse = 18,
    RemotePlaybackModifyRequest = 19,
    RemotePlaybackModifyResponse = 20,
    RemotePlaybackStateEvent = 21,
    AudioFrame = 22,
    VideoFrame = 23,
    DataFrame = 24,
    PresentationUrlAvailabilityEvent = 103,
    PresentationStartRequest = 104,
    PresentationStartResponse = 105,
    PresentationTerminationRequest = 106,
    PresentationTerminationResponse = 107,
    PresentationTerminationEvent = 108,
    PresentationConnectionOpenRequest = 109,
    PresentationConnectionOpenResponse = 110,
    PresentationConnectionCloseEvent = 113,
    RemotePlaybackAvailabilityEvent = 114,
    RemotePlaybackStartRequest = 115,
    RemotePlaybackStartResponse = 116,
    RemotePlaybackTerminationRequest = 117,
    RemotePlaybackTerminationResponse = 118,
    RemotePlaybackTerminationEvent = 119,
    AgentInfoEvent = 120,
    PresentationChangeEvent = 121,
    StreamingCapabilitiesRequest = 122,
    StreamingCapabilitiesResponse = 123,
    StreamingSessionStartRequest = 124,
    StreamingSessionStartResponse = 125,
    StreamingSessionModifyRequest = 126,
    StreamingSessionModifyResponse = 127,
    StreamingSessionTerminateRequest = 128,
    StreamingSessionTerminateResponse = 129,
    StreamingSessionTerminateEvent = 130,
    StreamingSessionSenderStatsEvent = 131,
    StreamingSessionReceiverStatsEvent = 132,
    AuthCapabilities = 1001,
    AuthSpake2Confirmation = 1003,
    AuthStatus = 1004,
    AuthSpake2Handshake = 1005,
}

/// Appends `value` to `out` using the shortest RFC 9000 big-endian
/// variable-length integer encoding.
///
/// Returns the number of bytes appended: 1, 2, 4, or 8. Returns
/// `VarUintError::Overflow` and leaves `out` unchanged if `value` is above
/// `MAX_VARUINT`.
pub fn encode_varuint(value: u64, out: &mut Vec<u8>) -> Result<usize, VarUintError> {
    // Each branch's range check guarantees that the tagged value fits in the
    // low 1, 2, or 4 bytes, so those bytes are taken from the 8-byte big-endian
    // representation instead of narrowing with `as`.
    if value <= 63 {
        out.extend_from_slice(&value.to_be_bytes()[7..]);
        Ok(1)
    } else if value <= 16_383 {
        let tagged = value | (0b01 << 14);
        out.extend_from_slice(&tagged.to_be_bytes()[6..]);
        Ok(2)
    } else if value <= 1_073_741_823 {
        let tagged = value | (0b10 << 30);
        out.extend_from_slice(&tagged.to_be_bytes()[4..]);
        Ok(4)
    } else if value <= MAX_VARUINT {
        let tagged = value | (0b11 << 62);
        out.extend_from_slice(&tagged.to_be_bytes());
        Ok(8)
    } else {
        Err(VarUintError::Overflow)
    }
}

/// Decodes an RFC 9000 variable-length integer from `input`, returning `(value,
/// bytes_consumed)`.
pub fn decode_varuint(input: &[u8]) -> Result<(u64, usize), VarUintError> {
    let &first = input.first().ok_or(VarUintError::Incomplete)?;
    // A `u8` shifted right by 6 bits is always in `0..=3`.
    let length = 1 << (first >> 6);
    let rest = input.get(1..length).ok_or(VarUintError::Incomplete)?;
    let mut decoded = u64::from(first & 0x3f);
    for &b in rest {
        decoded = (decoded << 8) | u64::from(b);
    }
    Ok((decoded, length))
}
