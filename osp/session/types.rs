// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Shared session routing, error, and outbound message types.

use std::error::Error;
use std::fmt;

use osp_cbor::CborError;

/// Active session mode on an OSP connection.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum SessionMode {
    Presentation,
    Remoting,
    Mirroring,
}

/// Kind of ordered media stream carried inside a Remoting session.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum MediaStreamKind {
    Audio,
    Video,
    Data,
    DataPrefetch,
}

/// QUIC or WebTransport stream routing target for an outbound OSP message.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum StreamTarget {
    /// Ordered control stream (`AgentInfo`, `Presentation`, `RemotePlayback`,
    /// capabilities, stats).
    ControlStream,
    /// Ordered media stream for one encoding inside a playback `epoch_id`.
    /// Embedders isolate audio, video, active still images, and prefetched
    /// images onto separate epoch-scoped streams so a large still image does
    /// not block audio or video, and seeks or swipes can abort stale epochs
    /// cleanly.
    OrderedMediaStream { epoch_id: u64, kind: MediaStreamKind, encoding_id: u64 },
    /// Dedicated unidirectional QUIC stream per video frame in `Mirroring` mode
    /// so late P-frames can be cancelled via `RESET_STREAM` without
    /// stalling newer frames.
    PerFrameUnidirectional { sequence_number: u64, is_keyframe: bool, deadline_us: u64 },
}

/// Framed OSP message paired with the transport stream target it should use.
#[derive(Debug, Clone, PartialEq, Eq)]
#[must_use]
pub struct OutboundMessage {
    pub target: StreamTarget,
    pub bytes: Vec<u8>,
}

impl OutboundMessage {
    /// Creates an outbound message addressed to `target`.
    pub fn new(target: StreamTarget, bytes: Vec<u8>) -> Self {
        Self { target, bytes }
    }

    /// Creates an outbound message addressed to `StreamTarget::ControlStream`.
    pub fn control(bytes: Vec<u8>) -> Self {
        Self::new(StreamTarget::ControlStream, bytes)
    }
}

/// Encoded `data-frame` paired with its assigned sequence number.
#[derive(Debug, Clone, PartialEq, Eq)]
#[must_use]
pub struct QueuedDataFrame {
    pub sequence_number: u64,
    pub message: OutboundMessage,
}

/// Errors returned by the sans-I/O controller and receiver engines.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub enum ProtoError {
    Cbor(CborError),
    AuthenticationFailed,
    Unauthenticated,
    InvalidSession,
}

impl fmt::Display for ProtoError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Cbor(err) => write!(f, "CBOR codec error: {err}"),
            Self::AuthenticationFailed => f.write_str("peer authentication failed"),
            Self::Unauthenticated => f.write_str("operation requires completed authentication"),
            Self::InvalidSession => write!(f, "invalid or inactive OSP session"),
        }
    }
}

impl Error for ProtoError {
    fn source(&self) -> Option<&(dyn Error + 'static)> {
        match self {
            Self::Cbor(err) => Some(err),
            Self::AuthenticationFailed | Self::Unauthenticated | Self::InvalidSession => None,
        }
    }
}

impl From<CborError> for ProtoError {
    fn from(err: CborError) -> Self {
        Self::Cbor(err)
    }
}
