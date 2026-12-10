// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Top-level OSP wire message enum, framing codecs, and QUIC `MessageDemuxer`.

use std::borrow::Cow;
use std::collections::HashMap;

use osp_cbor::{CborError, CborReader, CborWriter};
use osp_varuint::{decode_varuint, encode_varuint, MessageType, VarUintError};

use crate::agent::{self, AgentInfo, AuthSpake2PskStatus, AuthStatusResult};
use crate::common::OspResult;
use crate::presentation::{self, ConnectionMessage, UrlAvailability};

/// Default per-stream demuxer buffer limit (4 MiB, accommodating 4K IDR
/// bursts).
pub const DEFAULT_MAX_STREAM_BUFFER_BYTES: usize = 4 * 1024 * 1024;

/// Top-level decoded W3C Open Screen Protocol wire message.
#[derive(Debug, Clone, PartialEq)]
#[non_exhaustive]
pub enum OspMessage {
    AgentInfoRequest {
        request_id: u64,
    },
    AgentInfoResponse {
        request_id: u64,
        agent_info: AgentInfo,
    },
    AuthSpake2Handshake {
        initiation_token: Option<String>,
        psk_status: AuthSpake2PskStatus,
        public_value: Vec<u8>,
    },
    AuthSpake2Confirmation {
        confirmation_value: Vec<u8>,
    },
    AuthStatus {
        result: AuthStatusResult,
    },
    PresentationUrlAvailabilityRequest {
        request_id: u64,
        urls: Vec<String>,
        watch_duration_us: u64,
        watch_id: u64,
    },
    PresentationUrlAvailabilityResponse {
        request_id: u64,
        availabilities: Vec<UrlAvailability>,
    },
    PresentationStartRequest {
        request_id: u64,
        presentation_id: String,
        url: String,
    },
    PresentationStartResponse {
        request_id: u64,
        result: OspResult,
        connection_id: u64,
    },
    PresentationConnectionMessage {
        connection_id: u64,
        message: ConnectionMessage,
    },
    PresentationTerminationRequest {
        request_id: u64,
        presentation_id: String,
        reason: u64,
    },
    PresentationTerminationResponse {
        request_id: u64,
        result: OspResult,
    },
}

impl OspMessage {
    /// Returns the wire `MessageType` discriminant for this message.
    #[must_use]
    pub fn message_type(&self) -> MessageType {
        match self {
            Self::AgentInfoRequest { .. } => MessageType::AgentInfoRequest,
            Self::AgentInfoResponse { .. } => MessageType::AgentInfoResponse,
            Self::AuthSpake2Handshake { .. } => MessageType::AuthSpake2Handshake,
            Self::AuthSpake2Confirmation { .. } => MessageType::AuthSpake2Confirmation,
            Self::AuthStatus { .. } => MessageType::AuthStatus,
            Self::PresentationUrlAvailabilityRequest { .. } => {
                MessageType::PresentationUrlAvailabilityRequest
            }
            Self::PresentationUrlAvailabilityResponse { .. } => {
                MessageType::PresentationUrlAvailabilityResponse
            }
            Self::PresentationStartRequest { .. } => MessageType::PresentationStartRequest,
            Self::PresentationStartResponse { .. } => MessageType::PresentationStartResponse,
            Self::PresentationConnectionMessage { .. } => {
                MessageType::PresentationConnectionMessage
            }
            Self::PresentationTerminationRequest { .. } => {
                MessageType::PresentationTerminationRequest
            }
            Self::PresentationTerminationResponse { .. } => {
                MessageType::PresentationTerminationResponse
            }
        }
    }
}

/// Encodes `[VarUint(type_key)][CBOR payload]` per the W3C Open Screen Network
/// Protocol.
pub fn encode_framed_message(msg: &OspMessage) -> Result<Vec<u8>, CborError> {
    let mut out = Vec::with_capacity(128);
    encode_varuint(msg.message_type() as u64, &mut out)?;
    let mut w = CborWriter::from_vec(out);
    encode_cbor_payload(msg, &mut w)?;
    Ok(w.into_bytes())
}

/// Decodes one `[VarUint(type_key)][CBOR payload]` message from `input`,
/// returning `(msg, len)`.
///
/// Returns `CborError::Incomplete` if `input` ends before the message does,
/// and `VarUintError::UnknownMessageType` for a type key that this crate does
/// not decode, including OSP messages it does not implement yet.
pub fn decode_framed_message(input: &[u8]) -> Result<(OspMessage, usize), CborError> {
    let (raw_type, hdr_len) = decode_varuint(input).map_err(|e| match e {
        VarUintError::Incomplete => CborError::Incomplete,
        other => other.into(),
    })?;
    let msg_type = MessageType::try_from(raw_type)?;
    let mut r = CborReader::new(&input[hdr_len..]);
    let msg = decode_cbor_payload(msg_type, &mut r)?;
    Ok((msg, hdr_len + r.position()))
}

/// Module that encodes and decodes a message type.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
enum MessageArea {
    Agent,
    Presentation,
}

fn message_area(msg_type: MessageType) -> Option<MessageArea> {
    match msg_type {
        MessageType::AgentInfoRequest
        | MessageType::AgentInfoResponse
        | MessageType::AuthSpake2Handshake
        | MessageType::AuthSpake2Confirmation
        | MessageType::AuthStatus => Some(MessageArea::Agent),
        MessageType::PresentationUrlAvailabilityRequest
        | MessageType::PresentationUrlAvailabilityResponse
        | MessageType::PresentationStartRequest
        | MessageType::PresentationStartResponse
        | MessageType::PresentationConnectionMessage
        | MessageType::PresentationTerminationRequest
        | MessageType::PresentationTerminationResponse => Some(MessageArea::Presentation),
        _ => None,
    }
}

fn encode_cbor_payload(msg: &OspMessage, w: &mut CborWriter) -> Result<(), CborError> {
    match message_area(msg.message_type()) {
        Some(MessageArea::Agent) => agent::encode(msg, w),
        Some(MessageArea::Presentation) => presentation::encode(msg, w),
        None => Err(CborError::Malformed),
    }
}

fn decode_cbor_payload(
    msg_type: MessageType,
    r: &mut CborReader<'_>,
) -> Result<OspMessage, CborError> {
    match message_area(msg_type) {
        Some(MessageArea::Agent) => agent::decode(msg_type, r),
        Some(MessageArea::Presentation) => presentation::decode(msg_type, r),
        None => Err(VarUintError::UnknownMessageType(msg_type as u64).into()),
    }
}

/// Stateful per-QUIC-stream reassembler for `[VarUint(type_key)][CBOR payload]`
/// messages.
///
/// The demuxer keeps state for a stream only while part of a message is
/// buffered on it, and holds at most `max_buffer_bytes` for each such stream.
/// The caller bounds how many streams can be open at once, for example
/// through the QUIC stream limit.
#[derive(Debug)]
pub struct MessageDemuxer {
    streams: HashMap<u64, Vec<u8>>,
    max_buffer_bytes: usize,
}

impl Default for MessageDemuxer {
    fn default() -> Self {
        Self::new()
    }
}

impl MessageDemuxer {
    /// Creates a demuxer with `DEFAULT_MAX_STREAM_BUFFER_BYTES` per stream.
    #[must_use]
    pub fn new() -> Self {
        Self::with_max_buffer_bytes(DEFAULT_MAX_STREAM_BUFFER_BYTES)
    }

    /// Creates a demuxer that fails a stream once more than `max_buffer_bytes`
    /// of a partial message are queued on it. Raise the limit above the
    /// default when peers send large data frames, such as full-resolution
    /// still images.
    #[must_use]
    pub fn with_max_buffer_bytes(max_buffer_bytes: usize) -> Self {
        Self { streams: HashMap::new(), max_buffer_bytes }
    }

    /// Appends `data` to stream `stream_id` and returns every message it
    /// completes, in order. Set `fin` on the last data of the stream.
    ///
    /// Returns `CborError::LimitExceeded` if more than `max_buffer_bytes` of a
    /// partial message would stay queued, `CborError::Malformed` if `fin`
    /// arrives in the middle of a message, and any error from
    /// `decode_framed_message`. An error drops the stream's state and any
    /// messages this call had already decoded, so the caller must stop
    /// reading the stream: later data would be parsed from the middle of a
    /// message.
    pub fn push_stream_data(
        &mut self,
        stream_id: u64,
        data: &[u8],
        fin: bool,
    ) -> Result<Vec<OspMessage>, CborError> {
        let input = match self.streams.remove(&stream_id) {
            Some(mut pending) => {
                pending.extend_from_slice(data);
                Cow::Owned(pending)
            }
            None => Cow::Borrowed(data),
        };

        let mut messages = Vec::new();
        let mut offset = 0;
        while offset < input.len() {
            match decode_framed_message(&input[offset..]) {
                Ok((msg, consumed)) => {
                    messages.push(msg);
                    offset += consumed;
                }
                Err(CborError::Incomplete) => break,
                Err(err) => return Err(err),
            }
        }

        let partial = &input[offset..];
        if partial.is_empty() {
            return Ok(messages);
        }
        if fin {
            return Err(CborError::Malformed);
        }
        if partial.len() > self.max_buffer_bytes {
            return Err(CborError::LimitExceeded);
        }
        self.streams.insert(stream_id, partial.to_vec());
        Ok(messages)
    }

    /// Drops any partial message buffered on `stream_id`. Call this when the
    /// transport resets or abandons a stream before its `fin`.
    pub fn reset_stream(&mut self, stream_id: u64) {
        self.streams.remove(&stream_id);
    }
}
