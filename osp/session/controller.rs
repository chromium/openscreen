// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Sans-I/O OSP controller engine: optional authentication, capability
//! discovery, and presentation control.

use osp_messages::{
    encode_framed_message, AgentInfo, AuthStatusResult, MessageDemuxer, OspMessage, OspResult,
    StreamingCapabilities,
};

use crate::auth::{ControllerAuthenticator, SessionKey};
use crate::types::{OutboundMessage, ProtoError, SessionMode};

#[derive(Debug, Clone, PartialEq)]
#[non_exhaustive]
pub enum ControllerEvent {
    ReceiverInfo(AgentInfo),
    Authenticated { session_key: SessionKey },
    AuthenticationFailed,
    CapabilitiesReceived(StreamingCapabilities),
    PresentationStarted { connection_id: u64 },
    SessionTerminated,
}

#[derive(Debug, Clone, Default, PartialEq)]
#[must_use]
pub struct ControllerOutput {
    pub outbound_messages: Vec<OutboundMessage>,
    pub events: Vec<ControllerEvent>,
}

#[must_use]
pub struct OspControllerEngine {
    demuxer: MessageDemuxer,
    authenticator: Option<Box<dyn ControllerAuthenticator>>,
    next_request_id: u64,
    authenticated: bool,
    mode: Option<SessionMode>,
}

impl Default for OspControllerEngine {
    fn default() -> Self {
        Self::new()
    }
}

impl OspControllerEngine {
    /// Creates a controller engine for a transport that has already
    /// authenticated the peer (for example a Cast Streaming data session whose
    /// WebTransport certificate fingerprint came from Cast OFFER and ANSWER).
    pub fn new() -> Self {
        Self::build(None, true)
    }

    /// Creates an unauthenticated controller engine that runs `authenticator`
    /// during [`Self::start_handshake`].
    pub fn with_authenticator(authenticator: Box<dyn ControllerAuthenticator>) -> Self {
        Self::build(Some(authenticator), false)
    }

    fn build(authenticator: Option<Box<dyn ControllerAuthenticator>>, authenticated: bool) -> Self {
        Self {
            demuxer: MessageDemuxer::new(),
            authenticator,
            next_request_id: 1,
            authenticated,
            mode: None,
        }
    }

    #[must_use]
    pub fn is_authenticated(&self) -> bool {
        self.authenticated
    }

    #[must_use]
    fn alloc_request_id(&mut self) -> u64 {
        let id = self.next_request_id;
        self.next_request_id += 1;
        id
    }

    /// Returns the opening messages: an `agent-info-request`, followed by the
    /// authenticator's opening handshake message when unauthenticated.
    pub fn start_handshake(&mut self) -> Result<Vec<OutboundMessage>, ProtoError> {
        let info_req = OspMessage::AgentInfoRequest { request_id: self.alloc_request_id() };
        let mut outbound = vec![OutboundMessage::control(encode_framed_message(&info_req)?)];
        if let Some(auth) = &mut self.authenticator {
            let init = auth.initial_message();
            outbound.push(OutboundMessage::control(encode_framed_message(&init)?));
        }
        Ok(outbound)
    }

    pub fn request_capabilities(&mut self) -> Result<OutboundMessage, ProtoError> {
        let msg = OspMessage::StreamingCapabilitiesRequest { request_id: self.alloc_request_id() };
        Ok(OutboundMessage::control(encode_framed_message(&msg)?))
    }

    pub fn start_presentation(
        &mut self,
        presentation_id: &str,
        url: &str,
    ) -> Result<OutboundMessage, ProtoError> {
        self.mode = Some(SessionMode::Presentation);
        let msg = OspMessage::PresentationStartRequest {
            request_id: self.alloc_request_id(),
            presentation_id: presentation_id.to_owned(),
            url: url.to_owned(),
        };
        Ok(OutboundMessage::control(encode_framed_message(&msg)?))
    }

    pub fn terminate_session(&mut self) -> Result<OutboundMessage, ProtoError> {
        let Some(SessionMode::Presentation) = self.mode.take() else {
            return Err(ProtoError::InvalidSession);
        };
        let msg = OspMessage::PresentationTerminationRequest {
            request_id: self.alloc_request_id(),
            presentation_id: "pres-1".to_owned(),
            reason: 2,
        };
        Ok(OutboundMessage::control(encode_framed_message(&msg)?))
    }

    pub fn on_stream_data(
        &mut self,
        stream_id: u64,
        data: &[u8],
        fin: bool,
    ) -> Result<ControllerOutput, ProtoError> {
        let messages = self.demuxer.push_stream_data(stream_id, data, fin)?;
        let mut out = ControllerOutput::default();

        for msg in messages {
            match msg {
                OspMessage::AgentInfoResponse { agent_info, .. } => {
                    out.events.push(ControllerEvent::ReceiverInfo(agent_info));
                }
                OspMessage::AuthSpake2Handshake { psk_status, public_value, .. } => {
                    if let Some(auth) = &mut self.authenticator {
                        match auth.on_handshake(psk_status, &public_value) {
                            Ok(Some(reply)) => {
                                out.outbound_messages
                                    .push(OutboundMessage::control(encode_framed_message(&reply)?));
                            }
                            Ok(None) => {}
                            Err(_) => out.events.push(ControllerEvent::AuthenticationFailed),
                        }
                    }
                }
                OspMessage::AuthSpake2Confirmation { confirmation_value } => {
                    if let Some(auth) = &mut self.authenticator {
                        match auth.on_confirmation(&confirmation_value) {
                            Ok(session_key) => {
                                self.authenticated = true;
                                out.events.push(ControllerEvent::Authenticated { session_key });
                            }
                            Err(_) => out.events.push(ControllerEvent::AuthenticationFailed),
                        }
                    }
                }
                OspMessage::AuthStatus { result } => {
                    if self.authenticator.is_some() && result != AuthStatusResult::Authenticated {
                        out.events.push(ControllerEvent::AuthenticationFailed);
                    }
                }
                OspMessage::StreamingCapabilitiesResponse { capabilities, .. } => {
                    out.events.push(ControllerEvent::CapabilitiesReceived(capabilities));
                }
                OspMessage::PresentationStartResponse { result, connection_id, .. } => {
                    if result == OspResult::Success {
                        out.events.push(ControllerEvent::PresentationStarted { connection_id });
                    }
                }
                OspMessage::PresentationTerminationResponse { .. } => {
                    out.events.push(ControllerEvent::SessionTerminated);
                }
                _ => {}
            }
        }
        Ok(out)
    }
}
