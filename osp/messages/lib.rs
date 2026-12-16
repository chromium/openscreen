// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! W3C Open Screen Protocol message types, CDDL codecs, and streaming QUIC
//! `MessageDemuxer`.

#![forbid(unsafe_code)]

mod agent;
mod capabilities;
mod codec;
mod common;
mod frames;
mod framing;
mod offers;
mod presentation;
mod remote_playback;

pub use agent::{AgentCapabilities, AgentInfo, AuthSpake2PskStatus, AuthStatusResult};
pub use capabilities::{
    DisplayCapability, ReceiveAudioCapability, ReceiveVideoCapability, StreamingCapabilities,
    VideoHdrFormat,
};
pub use common::{MediaTimelineRange, OspResult, Ratio, VideoResolution};
pub use frames::{
    AudioFrame, DataFrame, ReceiverStatsAudio, ReceiverStatsVideo, StreamingBufferStatus,
    VideoFrame,
};
pub use framing::{
    decode_framed_message, encode_framed_message, MessageDemuxer, OspMessage,
    DEFAULT_MAX_STREAM_BUFFER_BYTES,
};
pub use offers::{
    AudioEncodingOffer, BitstreamFormat, Chromaticity, ColorInfo, ContentLightLevel,
    DataEncodingOffer, MasteringDisplay, MediaStreamOffer, MediaStreamRequest,
    StreamingSessionStartParams, StreamingSessionStartResponseParams, VideoEncodingOffer,
    VideoEncodingRequest,
};
pub use presentation::{ConnectionMessage, UrlAvailability};
pub use remote_playback::{
    ChangedTextTrack, MediaError, MediaErrorCode, RemotePlaybackControls, RemotePlaybackSource,
    RemotePlaybackState, TextTrackCue, TextTrackMode,
};
