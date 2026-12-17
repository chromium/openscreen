// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Top-level OSP wire message enum, framing codecs, and QUIC `MessageDemuxer`.

use std::collections::hash_map::Entry;
use std::collections::HashMap;

use osp_cbor::{CborError, CborReader, CborWriter};
use osp_varuint::{decode_varuint, encode_varuint, MessageType, VarUintError};

use crate::agent::{self, AgentInfo, AuthSpake2PskStatus, AuthStatusResult};
use crate::capabilities::{self, StreamingCapabilities};
use crate::common::OspResult;
use crate::frames::{
    self, AudioFrame, DataFrame, ReceiverStatsAudio, ReceiverStatsVideo, VideoFrame,
};
use crate::offers::{self, StreamingSessionStartParams, StreamingSessionStartResponseParams};
use crate::presentation::{self, ConnectionMessage, UrlAvailability};
use crate::remote_playback::{
    self, RemotePlaybackControls, RemotePlaybackSource, RemotePlaybackState,
};

/// Default per-stream demuxer buffer limit (4 MiB, accommodating 4K IDR
/// bursts).
pub const DEFAULT_MAX_STREAM_BUFFER_BYTES: usize = 4 * 1024 * 1024;

/// Defines `OspMessage` and its `message_type()` mapping from a single list of
/// variants so each variant stays bound to the matching `MessageType`.
macro_rules! define_osp_messages {
    (
        $(#[$meta:meta])*
        $vis:vis enum $name:ident {
            $( $variant:ident $body:tt ),* $(,)?
        }
    ) => {
        $(#[$meta])*
        $vis enum $name {
            $( $variant $body, )*
        }

        impl $name {
            /// Returns the wire `MessageType` discriminant for this message.
            #[must_use]
            pub fn message_type(&self) -> MessageType {
                define_osp_messages!(@match self [] $( $variant $body )*)
            }
        }
    };
    (@match $self:ident [ $($arms:tt)* ]) => {
        match $self {
            $($arms)*
        }
    };
    (@match $self:ident [ $($arms:tt)* ] $variant:ident { $($fields:tt)* } $($rest:tt)*) => {
        define_osp_messages!(@match $self [ $($arms)* Self::$variant { .. } => MessageType::$variant, ] $($rest)*)
    };
    (@match $self:ident [ $($arms:tt)* ] $variant:ident ( $($fields:tt)* ) $($rest:tt)*) => {
        define_osp_messages!(@match $self [ $($arms)* Self::$variant(..) => MessageType::$variant, ] $($rest)*)
    };
}

define_osp_messages! {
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
        StreamingCapabilitiesRequest {
            request_id: u64,
        },
        StreamingCapabilitiesResponse {
            request_id: u64,
            capabilities: StreamingCapabilities,
        },
        RemotePlaybackStartRequest {
            request_id: u64,
            remote_playback_id: u64,
            sources: Vec<RemotePlaybackSource>,
            controls: Option<RemotePlaybackControls>,
            remoting: Option<StreamingSessionStartParams>,
        },
        RemotePlaybackStartResponse {
            request_id: u64,
            state: Option<RemotePlaybackState>,
            remoting: Option<StreamingSessionStartResponseParams>,
        },
        RemotePlaybackModifyRequest {
            request_id: u64,
            remote_playback_id: u64,
            controls: RemotePlaybackControls,
        },
        RemotePlaybackModifyResponse {
            request_id: u64,
            result: OspResult,
            state: Option<RemotePlaybackState>,
        },
        RemotePlaybackStateEvent {
            remote_playback_id: u64,
            state: RemotePlaybackState,
        },
        RemotePlaybackTerminationRequest {
            request_id: u64,
            remote_playback_id: u64,
            reason: u64,
        },
        RemotePlaybackTerminationResponse {
            request_id: u64,
            result: OspResult,
        },
        StreamingSessionStartRequest {
            request_id: u64,
            params: StreamingSessionStartParams,
        },
        StreamingSessionStartResponse {
            request_id: u64,
            params: StreamingSessionStartResponseParams,
        },
        StreamingSessionTerminateRequest {
            request_id: u64,
            streaming_session_id: u64,
        },
        StreamingSessionTerminateResponse {
            request_id: u64,
        },
        StreamingSessionReceiverStatsEvent {
            streaming_session_id: u64,
            system_time_us: u64,
            audio: Vec<ReceiverStatsAudio>,
            video: Vec<ReceiverStatsVideo>,
        },
        AudioFrame(AudioFrame),
        VideoFrame(VideoFrame),
        DataFrame(DataFrame),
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
    Capabilities,
    Offers,
    RemotePlayback,
    Frames,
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
        MessageType::StreamingCapabilitiesRequest | MessageType::StreamingCapabilitiesResponse => {
            Some(MessageArea::Capabilities)
        }
        MessageType::StreamingSessionStartRequest
        | MessageType::StreamingSessionStartResponse
        | MessageType::StreamingSessionTerminateRequest
        | MessageType::StreamingSessionTerminateResponse => Some(MessageArea::Offers),
        MessageType::RemotePlaybackStartRequest
        | MessageType::RemotePlaybackStartResponse
        | MessageType::RemotePlaybackModifyRequest
        | MessageType::RemotePlaybackModifyResponse
        | MessageType::RemotePlaybackStateEvent
        | MessageType::RemotePlaybackTerminationRequest
        | MessageType::RemotePlaybackTerminationResponse => Some(MessageArea::RemotePlayback),
        MessageType::AudioFrame
        | MessageType::VideoFrame
        | MessageType::DataFrame
        | MessageType::StreamingSessionReceiverStatsEvent => Some(MessageArea::Frames),
        _ => None,
    }
}

fn encode_cbor_payload(msg: &OspMessage, w: &mut CborWriter) -> Result<(), CborError> {
    match message_area(msg.message_type()) {
        Some(MessageArea::Agent) => agent::encode(msg, w),
        Some(MessageArea::Presentation) => presentation::encode(msg, w),
        Some(MessageArea::Capabilities) => capabilities::encode(msg, w),
        Some(MessageArea::Offers) => offers::encode(msg, w),
        Some(MessageArea::RemotePlayback) => remote_playback::encode(msg, w),
        Some(MessageArea::Frames) => frames::encode(msg, w),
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
        Some(MessageArea::Capabilities) => capabilities::decode(msg_type, r),
        Some(MessageArea::Offers) => offers::decode(msg_type, r),
        Some(MessageArea::RemotePlayback) => remote_playback::decode(msg_type, r),
        Some(MessageArea::Frames) => frames::decode(msg_type, r),
        None => Err(VarUintError::UnknownMessageType(msg_type as u64).into()),
    }
}

fn decode_available_messages(
    input: &[u8],
    messages: &mut Vec<OspMessage>,
) -> Result<usize, CborError> {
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
    Ok(offset)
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
        let mut messages = Vec::new();
        match self.streams.entry(stream_id) {
            Entry::Vacant(vacant) => {
                let offset = decode_available_messages(data, &mut messages)?;
                let partial = &data[offset..];
                if partial.is_empty() {
                    return Ok(messages);
                }
                if fin {
                    return Err(CborError::Malformed);
                }
                if partial.len() > self.max_buffer_bytes {
                    return Err(CborError::LimitExceeded);
                }
                vacant.insert(partial.to_vec());
            }
            Entry::Occupied(mut occupied) => {
                let pending = occupied.get_mut();
                pending.extend_from_slice(data);
                let offset = match decode_available_messages(pending, &mut messages) {
                    Ok(offset) => offset,
                    Err(err) => {
                        occupied.remove();
                        return Err(err);
                    }
                };
                if offset == pending.len() {
                    occupied.remove();
                    return Ok(messages);
                }
                if fin {
                    occupied.remove();
                    return Err(CborError::Malformed);
                }
                if offset > 0 {
                    pending.drain(..offset);
                }
                if pending.len() > self.max_buffer_bytes {
                    occupied.remove();
                    return Err(CborError::LimitExceeded);
                }
            }
        }
        Ok(messages)
    }

    /// Drops any partial message buffered on `stream_id`. Call this when the
    /// transport resets or abandons a stream before its `fin`.
    pub fn reset_stream(&mut self, stream_id: u64) {
        self.streams.remove(&stream_id);
    }
}
