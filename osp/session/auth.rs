// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Pluggable authentication traits for [`crate::OspControllerEngine`] and
//! [`crate::OspReceiverEngine`].
//!
//! Transports that already authenticate peers at the transport layer (such as
//! Cast Streaming WebTransport data sessions) construct the engines without an
//! authenticator. Standalone W3C OSP embedders supply a SPAKE2 authenticator
//! without forcing `osp_session` to depend on cryptography directly.

use std::fmt;

use osp_messages::{AuthSpake2PskStatus, AuthStatusResult, OspMessage};

use crate::types::ProtoError;

/// Derived 32-byte OSP authentication session key.
#[derive(Clone, PartialEq, Eq)]
#[must_use]
pub struct SessionKey([u8; 32]);

impl SessionKey {
    /// Wraps a 32-byte derived session key.
    pub const fn new(bytes: [u8; 32]) -> Self {
        Self(bytes)
    }

    /// Returns the raw 32-byte session key.
    #[must_use]
    pub const fn as_bytes(&self) -> &[u8; 32] {
        &self.0
    }
}

impl From<[u8; 32]> for SessionKey {
    fn from(bytes: [u8; 32]) -> Self {
        Self(bytes)
    }
}

impl fmt::Debug for SessionKey {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("SessionKey([REDACTED])")
    }
}

/// Controller-side OSP peer authentication handshake.
pub trait ControllerAuthenticator: Send {
    /// Returns the opening handshake message (for example
    /// `auth-spake2-handshake`).
    fn initial_message(&mut self) -> OspMessage;

    /// Handles the peer's handshake response and optionally emits a
    /// confirmation message.
    fn on_handshake(
        &mut self,
        psk_status: AuthSpake2PskStatus,
        public_value: &[u8],
    ) -> Result<Option<OspMessage>, ProtoError>;

    /// Verifies the peer's final confirmation and returns the derived 32-byte
    /// session key.
    fn on_confirmation(&mut self, confirmation_value: &[u8]) -> Result<SessionKey, ProtoError>;
}

/// Receiver-side OSP peer authentication handshake.
pub trait ReceiverAuthenticator: Send {
    /// Handles the controller's opening handshake and returns the receiver's
    /// `auth-spake2-handshake` message on success, or an [`AuthStatusResult`]
    /// failure code.
    fn on_handshake(
        &mut self,
        initiation_token: Option<&str>,
        public_value: &[u8],
    ) -> Result<OspMessage, AuthStatusResult>;

    /// Verifies the controller's confirmation and returns `(confirmation_msg,
    /// session_key)` on success, or an [`AuthStatusResult`] failure code.
    fn on_confirmation(
        &mut self,
        confirmation_value: &[u8],
    ) -> Result<(OspMessage, SessionKey), AuthStatusResult>;
}
