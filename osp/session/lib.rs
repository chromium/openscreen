// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Sans-I/O W3C Open Screen Protocol session types, authentication traits,
//! and stream negotiation.

#![forbid(unsafe_code)]

mod auth;
mod negotiation;
mod types;

pub use auth::{ControllerAuthenticator, ReceiverAuthenticator, SessionKey};
pub use negotiation::{
    build_capabilities, negotiate_offers, same_codec_family, NegotiatedStreams,
    NegotiatedVideoConfig, OspReceiverConfig,
};
pub use types::{
    MediaStreamKind, OutboundMessage, ProtoError, QueuedDataFrame, SessionMode, StreamTarget,
};
