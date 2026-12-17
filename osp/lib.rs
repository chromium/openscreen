// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C Open Screen Protocol (`//osp`) implementation for Open Screen.
//!
//! Rust embedders depend directly on `//osp` (`use osp::...`).

pub use osp_cbor as cbor;
pub use osp_messages as messages;
pub use osp_session as session;
pub use osp_varuint as varuint;

pub use osp_messages::{
    decode_framed_message, encode_framed_message, AudioFrame, DataFrame, MessageDemuxer,
    OspMessage, RemotePlaybackControls, StreamingBufferStatus, VideoFrame,
};
pub use osp_session::{
    ControllerAuthenticator, ControllerEvent, ControllerOutput, MediaStreamKind,
    OspControllerEngine, OspReceiverConfig, OspReceiverEngine, OutboundMessage, ProtoError,
    QueuedDataFrame, ReceiverAuthenticator, ReceiverEvent, ReceiverOutput, SessionKey, SessionMode,
    StreamTarget,
};
