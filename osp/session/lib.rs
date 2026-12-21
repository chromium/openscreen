// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Sans-I/O W3C Open Screen Protocol Controller and Receiver session state
//! machines.

#![forbid(unsafe_code)]

mod auth;
mod controller;
mod negotiation;
mod receiver;
mod types;

pub use auth::{ControllerAuthenticator, ReceiverAuthenticator, SessionKey};
pub use controller::{ControllerEvent, ControllerOutput, OspControllerEngine};
pub use negotiation::{
    build_capabilities, negotiate_offers, same_codec_family, NegotiatedStreams,
    NegotiatedVideoConfig, OspReceiverConfig,
};
pub use receiver::{
    ActiveCaptionCue, OspReceiverEngine, PlaybackControlUpdate, ReceiverEvent, ReceiverOutput,
};
pub use types::{
    MediaStreamKind, OutboundMessage, ProtoError, QueuedDataFrame, SessionMode, StreamTarget,
};
