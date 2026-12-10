// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C Open Screen Protocol message types, CDDL codecs, and streaming QUIC
//! `MessageDemuxer`.

#![forbid(unsafe_code)]

mod agent;
mod codec;
mod common;
mod framing;
mod presentation;

pub use agent::{AgentCapabilities, AgentInfo, AuthSpake2PskStatus, AuthStatusResult};
pub use common::OspResult;
pub use framing::{
    decode_framed_message, encode_framed_message, MessageDemuxer, OspMessage,
    DEFAULT_MAX_STREAM_BUFFER_BYTES,
};
pub use presentation::{ConnectionMessage, UrlAvailability};
