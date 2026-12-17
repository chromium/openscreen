// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Sans-I/O OSP receiver engine: optional authentication, capability
//! advertisement, and presentation control.

use osp_messages::{
    encode_framed_message, AgentCapabilities, AgentInfo, AuthStatusResult, ConnectionMessage,
    MessageDemuxer, OspMessage, OspResult, UrlAvailability,
};

use crate::auth::{ReceiverAuthenticator, SessionKey};
use crate::negotiation::{build_capabilities, OspReceiverConfig};
use crate::types::{OutboundMessage, ProtoError};

#[derive(Debug, Clone, PartialEq)]
#[non_exhaustive]
pub enum ReceiverEvent {
    Authenticated { session_key: SessionKey },
    AuthenticationFailed,
    PresentationStarted { presentation_id: String, url: String, connection_id: u64 },
    PresentationMessage { connection_id: u64, message: ConnectionMessage },
    StreamEnded { stream_id: u64 },
    SessionTerminated { session_id: u64 },
}

#[derive(Debug, Clone, Default, PartialEq)]
#[must_use]
pub struct ReceiverOutput {
    pub outbound_messages: Vec<OutboundMessage>,
    pub events: Vec<ReceiverEvent>,
}

#[must_use]
pub struct OspReceiverEngine {
    cfg: OspReceiverConfig,
    demuxer: MessageDemuxer,
    authenticator: Option<Box<dyn ReceiverAuthenticator>>,
    authenticated: bool,
    next_connection_id: u64,
}

impl OspReceiverEngine {
    /// Creates a receiver engine for a transport that has already authenticated
    /// the peer (for example a Cast Streaming data session whose WebTransport
    /// certificate fingerprint came from Cast OFFER and ANSWER).
    pub fn new(cfg: OspReceiverConfig) -> Self {
        Self::build(cfg, None, true)
    }

    /// Creates an unauthenticated receiver engine that verifies incoming peers
    /// with `authenticator`.
    pub fn with_authenticator(
        cfg: OspReceiverConfig,
        authenticator: Box<dyn ReceiverAuthenticator>,
    ) -> Self {
        Self::build(cfg, Some(authenticator), false)
    }

    fn build(
        cfg: OspReceiverConfig,
        authenticator: Option<Box<dyn ReceiverAuthenticator>>,
        authenticated: bool,
    ) -> Self {
        let demuxer = MessageDemuxer::with_max_buffer_bytes(cfg.max_stream_buffer_bytes);
        Self { cfg, demuxer, authenticator, authenticated, next_connection_id: 1 }
    }

    #[must_use]
    pub fn is_authenticated(&self) -> bool {
        self.authenticated
    }

    pub fn on_stream_data(
        &mut self,
        stream_id: u64,
        data: &[u8],
        fin: bool,
    ) -> Result<ReceiverOutput, ProtoError> {
        let messages = self.demuxer.push_stream_data(stream_id, data, fin)?;
        let mut out = ReceiverOutput::default();
        for msg in messages {
            self.handle_message(msg, &mut out)?;
        }
        if fin {
            out.events.push(ReceiverEvent::StreamEnded { stream_id });
        }
        Ok(out)
    }

    fn push_control(out: &mut ReceiverOutput, msg: &OspMessage) -> Result<(), ProtoError> {
        let bytes = encode_framed_message(msg)?;
        out.outbound_messages.push(OutboundMessage::control(bytes));
        Ok(())
    }

    fn handle_message(
        &mut self,
        msg: OspMessage,
        out: &mut ReceiverOutput,
    ) -> Result<(), ProtoError> {
        match msg {
            OspMessage::AgentInfoRequest { request_id } => {
                let resp = OspMessage::AgentInfoResponse {
                    request_id,
                    agent_info: AgentInfo {
                        display_name: self.cfg.display_name.clone(),
                        model_name: self.cfg.model_name.clone(),
                        capabilities: AgentCapabilities::RECEIVE_AUDIO
                            | AgentCapabilities::RECEIVE_VIDEO
                            | AgentCapabilities::RECEIVE_PRESENTATION
                            | AgentCapabilities::RECEIVE_REMOTE_PLAYBACK
                            | AgentCapabilities::RECEIVE_STREAMING,
                        state_token: "ready-v1".to_owned(),
                        locales: vec!["en-US".to_owned()],
                    },
                };
                Self::push_control(out, &resp)?;
            }
            OspMessage::AuthSpake2Handshake { .. } | OspMessage::AuthSpake2Confirmation { .. }
                if self.authenticator.is_none() =>
            {
                // The transport already authenticated the controller, so a
                // SPAKE2 exchange can neither grant nor revoke trust.
                Self::push_control(
                    out,
                    &OspMessage::AuthStatus { result: AuthStatusResult::Authenticated },
                )?;
            }
            OspMessage::AuthSpake2Handshake { initiation_token, public_value, .. } => {
                let Some(auth) = &mut self.authenticator else {
                    return Err(ProtoError::AuthenticationFailed);
                };
                match auth.on_handshake(initiation_token.as_deref(), &public_value) {
                    Ok(reply) => Self::push_control(out, &reply)?,
                    Err(result) => {
                        Self::push_control(out, &OspMessage::AuthStatus { result })?;
                        out.events.push(ReceiverEvent::AuthenticationFailed);
                    }
                }
            }
            OspMessage::AuthSpake2Confirmation { confirmation_value } => {
                let Some(auth) = &mut self.authenticator else {
                    return Err(ProtoError::AuthenticationFailed);
                };
                match auth.on_confirmation(&confirmation_value) {
                    Ok((reply, session_key)) => {
                        self.authenticated = true;
                        Self::push_control(out, &reply)?;
                        Self::push_control(
                            out,
                            &OspMessage::AuthStatus { result: AuthStatusResult::Authenticated },
                        )?;
                        out.events.push(ReceiverEvent::Authenticated { session_key });
                    }
                    Err(result) => {
                        self.authenticated = false;
                        Self::push_control(out, &OspMessage::AuthStatus { result })?;
                        out.events.push(ReceiverEvent::AuthenticationFailed);
                    }
                }
            }
            OspMessage::PresentationUrlAvailabilityRequest { request_id, urls, .. } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                let availabilities = urls
                    .iter()
                    .map(|u| {
                        if u.starts_with("https://") || u.starts_with("http://") {
                            UrlAvailability::Available
                        } else {
                            UrlAvailability::Invalid
                        }
                    })
                    .collect();
                Self::push_control(
                    out,
                    &OspMessage::PresentationUrlAvailabilityResponse { request_id, availabilities },
                )?;
            }
            OspMessage::PresentationStartRequest { request_id, presentation_id, url } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                let conn_id = self.next_connection_id;
                self.next_connection_id += 1;
                Self::push_control(
                    out,
                    &OspMessage::PresentationStartResponse {
                        request_id,
                        result: OspResult::Success,
                        connection_id: conn_id,
                    },
                )?;
                out.events.push(ReceiverEvent::PresentationStarted {
                    presentation_id,
                    url,
                    connection_id: conn_id,
                });
            }
            OspMessage::PresentationConnectionMessage { connection_id, message } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                out.events.push(ReceiverEvent::PresentationMessage { connection_id, message });
            }
            OspMessage::PresentationTerminationRequest { request_id, .. } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                Self::push_control(
                    out,
                    &OspMessage::PresentationTerminationResponse {
                        request_id,
                        result: OspResult::Success,
                    },
                )?;
                out.events.push(ReceiverEvent::SessionTerminated { session_id: 0 });
            }
            OspMessage::StreamingCapabilitiesRequest { request_id } => {
                if !self.authenticated {
                    return Err(ProtoError::Unauthenticated);
                }
                Self::push_control(
                    out,
                    &OspMessage::StreamingCapabilitiesResponse {
                        request_id,
                        capabilities: build_capabilities(&self.cfg),
                    },
                )?;
            }
            _ => {}
        }
        Ok(())
    }
}
