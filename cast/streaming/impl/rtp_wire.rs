// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Cast Streaming wire format parser.
//!
//! Cast Streaming uses a specialized subset of RFC 3550 RTP and RTCP with
//! custom extensions, including:
//! - Cast RTP headers with custom truncated frame IDs and bitfield flags
//! - Adaptive latency extensions
//! - Custom RTCP feedback messages (CAST/CST2 ACK and loss NACK bitvectors)
//! - Receiver event log messages
//!
//! Because no public crate supports Cast's specialized wire formats and
//! bit-packing rules, this crate provides a panic-free wire parser using
//! safe Rust slice operations and CXX FFI bindings.

mod rtp_wire_builder;
mod rtp_wire_io;
mod rtp_wire_parser;

pub use rtp_wire_builder::{build_rtp_packet, build_sender_report_packet};
pub use rtp_wire_parser::{
    inspect_packet_for_routing, parse_compound_rtcp, parse_rtcp_common_header,
    parse_rtcp_report_block, parse_rtp_packet, parse_sender_report_packet,
};

// ============================================================================
// CXX FFI Declarations
// ============================================================================

#[cxx::bridge(namespace = "openscreen::cast")]
pub mod ffi {
    /// Apparent packet routing type.
    #[derive(Copy, Clone, PartialEq, Eq, Debug)]
    #[repr(u8)]
    pub enum ApparentType {
        Unknown = 0,
        Rtp = 1,
        Rtcp = 2,
    }

    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    pub struct RoutingResult {
        pub apparent_type: ApparentType,
        /// Synchronization Source (SSRC) identifier per RFC 3550.
        pub ssrc: u32,
    }

    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    pub struct WireRtcpCommonHeader {
        pub packet_type: u8,
        pub report_count_or_subtype: u8,
        pub payload_size: usize,
    }

    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    pub struct WireRtcpReportBlock {
        /// Synchronization Source (SSRC) identifier per RFC 3550.
        pub ssrc: u32,
        pub packet_fraction_lost_numerator: i32,
        pub cumulative_packets_lost: i32,
        pub extended_high_sequence_number: u32,
        pub jitter_ticks: u32,
        pub last_status_report_id: u32,
        pub delay_since_last_report_ticks: u32,
    }

    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    pub struct WireSenderReport {
        pub has_sender_report: bool,
        pub ntp_timestamp: u64,
        pub truncated_rtp_timestamp: u32,
        pub send_packet_count: u32,
        pub send_octet_count: u32,
        pub has_report_block: bool,
        pub report_block: WireRtcpReportBlock,
    }

    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    pub struct WireRtpPacket {
        pub payload_type: u8,
        pub sequence_number: u16,
        pub truncated_rtp_timestamp: u32,
        pub is_key_frame: bool,
        pub truncated_frame_id: u8,
        pub packet_id: u16,
        pub max_packet_id: u16,
        pub has_referenced_frame_id: bool,
        pub truncated_referenced_frame_id: u8,
        pub has_new_playout_delay: bool,
        pub new_playout_delay_ms: u16,
        pub payload_offset: usize,
        pub payload_len: usize,
    }

    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    pub struct WireRtpPacketBuildParams {
        pub payload_type: u8,
        pub is_last_packet: bool,
        pub sequence_number: u16,
        pub truncated_rtp_timestamp: u32,
        pub sender_ssrc: u32,
        pub is_key_frame: bool,
        pub truncated_frame_id: u8,
        pub packet_id: u16,
        pub max_packet_id: u16,
        pub truncated_referenced_frame_id: u8,
        pub has_new_playout_delay: bool,
        pub new_playout_delay_ms: u16,
    }

    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    pub struct WirePacketNack {
        pub frame_id: i64,
        pub packet_id: u16,
    }

    #[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
    pub struct WireReceiverEventLog {
        pub wire_type: u8,
        pub timestamp_delta_ms: u16,
        pub delay_delta_or_packet_id: u16,
    }

    #[derive(Debug, Default, Clone, PartialEq, Eq)]
    pub struct WireReceiverFrameLogMessage {
        pub truncated_rtp_timestamp: u32,
        pub raw_timestamp_ms: u32,
        pub events: Vec<WireReceiverEventLog>,
    }

    #[derive(Debug, Default, Clone, PartialEq, Eq)]
    pub struct WireCompoundRtcp {
        pub has_receiver_reference_ntp_time: bool,
        pub receiver_reference_ntp_time: u64,
        pub has_receiver_report: bool,
        pub receiver_report: WireRtcpReportBlock,
        pub log_messages: Vec<WireReceiverFrameLogMessage>,
        pub has_checkpoint_frame_id: bool,
        pub checkpoint_frame_id: i64,
        pub target_playout_delay_ms: u16,
        pub received_frames: Vec<i64>,
        pub packet_nacks: Vec<WirePacketNack>,
        pub picture_loss_indicator: bool,
    }

    extern "Rust" {
        fn inspect_packet_for_routing(packet: &[u8]) -> RoutingResult;
        fn parse_rtcp_common_header(buffer: &[u8], out: &mut WireRtcpCommonHeader) -> bool;
        fn parse_rtcp_report_block(
            buffer: &[u8],
            report_count: usize,
            target_ssrc: u32,
            out: &mut WireRtcpReportBlock,
        ) -> bool;
        fn parse_sender_report_packet(
            buffer: &[u8],
            sender_ssrc: u32,
            receiver_ssrc: u32,
            out: &mut WireSenderReport,
        ) -> bool;
        fn parse_rtp_packet(buffer: &[u8], sender_ssrc: u32, out: &mut WireRtpPacket) -> bool;
        fn parse_compound_rtcp(
            buffer: &[u8],
            receiver_ssrc: u32,
            sender_ssrc: u32,
            max_feedback_frame_id: i64,
            out: &mut WireCompoundRtcp,
        ) -> bool;
        fn build_rtp_packet(
            params: &WireRtpPacketBuildParams,
            payload: &[u8],
            out: &mut [u8],
        ) -> usize;
        fn build_sender_report_packet(
            sender_ssrc: u32,
            report: &WireSenderReport,
            out: &mut [u8],
        ) -> usize;
    }
}

// ============================================================================
// Wire Format Constants
// ============================================================================

pub(crate) const RTP_PACKET_MIN_VALID_SIZE: usize = 18;
pub(crate) const RTP_REQUIRED_FIRST_BYTE: u8 = 0b1000_0000;
pub(crate) const RTP_MARKER_BIT_MASK: u8 = 0b1000_0000;
pub(crate) const RTP_PAYLOAD_TYPE_MASK: u8 = 0b0111_1111;
pub(crate) const RTP_KEY_FRAME_BIT_MASK: u8 = 0b1000_0000;
pub(crate) const RTP_HAS_REF_FRAME_ID_BIT_MASK: u8 = 0b0100_0000;
pub(crate) const RTP_EXTENSION_COUNT_MASK: u8 = 0b0011_1111;
pub(crate) const ADAPTIVE_LATENCY_RTP_EXTENSION_TYPE: u8 = 1;
pub(crate) const NUM_EXTENSION_DATA_SIZE_FIELD_BITS: u32 = 10;
pub(crate) const ALL_PACKETS_LOST: u16 = 0xffff;

pub(crate) const RTCP_COMMON_HEADER_SIZE: usize = 4;
pub(crate) const RTCP_REQUIRED_VERSION_AND_PADDING_BITS: u8 = 0b100;
pub(crate) const RTCP_REPORT_COUNT_FIELD_NUM_BITS: u32 = 5;
pub(crate) const RTCP_REPORT_COUNT_MASK: u8 = 0x1f;
pub(crate) const RTCP_CUMULATIVE_PACKETS_FIELD_NUM_BITS: u32 = 24;
pub(crate) const RTCP_CUMULATIVE_PACKETS_MASK: u32 = 0x00ff_ffff;
pub(crate) const RTCP_REPORT_BLOCK_SIZE: usize = 24;
pub(crate) const RTCP_SENDER_REPORT_SIZE: usize = 24;
pub(crate) const RTCP_RECEIVER_REPORT_SIZE: usize = 4;
pub(crate) const RTCP_FEEDBACK_HEADER_SIZE: usize = 16;
pub(crate) const RTCP_FEEDBACK_LOSS_FIELD_SIZE: usize = 4;
pub(crate) const RTCP_FEEDBACK_ACK_HEADER_SIZE: usize = 6;
pub(crate) const RTCP_EXTENDED_REPORT_HEADER_SIZE: usize = 4;
pub(crate) const RTCP_RECEIVER_REF_TIME_REPORT_BLOCK_TYPE: u8 = 4;
pub(crate) const RTCP_PICTURE_LOSS_INDICATOR_HEADER_SIZE: usize = 8;

pub(crate) const CAST_IDENTIFIER_WORD: u32 = u32::from_be_bytes(*b"CAST");
pub(crate) const CST2_IDENTIFIER_WORD: u32 = u32::from_be_bytes(*b"CST2");
pub(crate) const TIME_SYNC_REQUEST_NAME: u32 = u32::from_be_bytes(*b"TIME");

use strum::FromRepr;

// ============================================================================
// Wire Enums
// ============================================================================

impl Default for ffi::ApparentType {
    fn default() -> Self {
        Self::Unknown
    }
}

/// RTCP packet type constants (RFC 3550 & RFC 4585).
#[derive(Copy, Clone, PartialEq, Eq, Debug, FromRepr)]
#[repr(u8)]
pub enum RtcpPacketType {
    SenderReport = 200,
    ReceiverReport = 201,
    SourceDescription = 202,
    ApplicationDefined = 204,
    PayloadSpecific = 206,
    ExtendedReports = 207,
}

/// Cast-specific RTCP message subtypes.
#[derive(Copy, Clone, PartialEq, Eq, Debug, FromRepr)]
#[repr(u8)]
pub enum RtcpSubtype {
    PictureLossIndicator = 1,
    ReceiverLog = 2,
    Feedback = 15,
}
