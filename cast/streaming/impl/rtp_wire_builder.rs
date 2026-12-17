// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Cast Streaming RTP and RTCP wire-format builders.

use crate::rtp_wire_io::{WriteError, Writer};
use crate::{
    ffi, RtcpPacketType, ADAPTIVE_LATENCY_RTP_EXTENSION_TYPE, ALL_PACKETS_LOST,
    NUM_EXTENSION_DATA_SIZE_FIELD_BITS, RTCP_CUMULATIVE_PACKETS_FIELD_NUM_BITS,
    RTCP_CUMULATIVE_PACKETS_MASK, RTCP_REPORT_BLOCK_SIZE, RTCP_REPORT_COUNT_FIELD_NUM_BITS,
    RTCP_REPORT_COUNT_MASK, RTCP_REQUIRED_VERSION_AND_PADDING_BITS, RTCP_SENDER_REPORT_SIZE,
    RTP_HAS_REF_FRAME_ID_BIT_MASK, RTP_KEY_FRAME_BIT_MASK, RTP_MARKER_BIT_MASK,
    RTP_PAYLOAD_TYPE_MASK, RTP_REQUIRED_FIRST_BYTE,
};

pub(crate) fn write_rtcp_common_header(
    writer: &mut Writer<'_>,
    packet_type: RtcpPacketType,
    report_count_or_subtype: u8,
    payload_size: usize,
) -> Result<(), WriteError> {
    if report_count_or_subtype > RTCP_REPORT_COUNT_MASK || payload_size % 4 != 0 {
        return Err(WriteError::InvalidArgument);
    }
    let word_count = u16::try_from(payload_size / 4).map_err(|_| WriteError::InvalidArgument)?;
    let byte0 = (RTCP_REQUIRED_VERSION_AND_PADDING_BITS << RTCP_REPORT_COUNT_FIELD_NUM_BITS)
        | (report_count_or_subtype & RTCP_REPORT_COUNT_MASK);
    writer.write_u8(byte0)?;
    writer.write_u8(packet_type as u8)?;
    writer.write_u16_be(word_count)?;
    Ok(())
}

pub(crate) fn write_rtcp_report_block(
    writer: &mut Writer<'_>,
    rb: &ffi::WireRtcpReportBlock,
) -> Result<(), WriteError> {
    let fraction_lost =
        u8::try_from(rb.packet_fraction_lost_numerator).map_err(|_| WriteError::InvalidArgument)?;
    let cumulative_lost =
        u32::try_from(rb.cumulative_packets_lost).map_err(|_| WriteError::InvalidArgument)?;
    if cumulative_lost > RTCP_CUMULATIVE_PACKETS_MASK {
        return Err(WriteError::InvalidArgument);
    }
    let loss_word = (u32::from(fraction_lost) << RTCP_CUMULATIVE_PACKETS_FIELD_NUM_BITS)
        | (cumulative_lost & RTCP_CUMULATIVE_PACKETS_MASK);
    writer.write_u32_be(rb.ssrc)?;
    writer.write_u32_be(loss_word)?;
    writer.write_u32_be(rb.extended_high_sequence_number)?;
    writer.write_u32_be(rb.jitter_ticks)?;
    writer.write_u32_be(rb.last_status_report_id)?;
    writer.write_u32_be(rb.delay_since_last_report_ticks)?;
    Ok(())
}

/// Serializes a Cast RTP packet (RTP header + Cast header + optional adaptive
/// latency extension + payload) into `out`. Returns the number of bytes written,
/// or 0 on invalid parameters or insufficient output capacity.
pub fn build_rtp_packet(
    params: &ffi::WireRtpPacketBuildParams,
    payload: &[u8],
    out: &mut [u8],
) -> usize {
    if params.max_packet_id == ALL_PACKETS_LOST || params.packet_id > params.max_packet_id {
        return 0;
    }

    let mut writer = Writer::new(out);
    let res = (|| -> Result<(), WriteError> {
        // RTP Header (12 bytes).
        writer.write_u8(RTP_REQUIRED_FIRST_BYTE)?;
        let marker_and_pt = (if params.is_last_packet { RTP_MARKER_BIT_MASK } else { 0 })
            | (params.payload_type & RTP_PAYLOAD_TYPE_MASK);
        writer.write_u8(marker_and_pt)?;
        writer.write_u16_be(params.sequence_number)?;
        writer.write_u32_be(params.truncated_rtp_timestamp)?;
        writer.write_u32_be(params.sender_ssrc)?;

        // Cast Header (7 bytes, always includes 8-bit referenced frame ID).
        let flags_and_ext_count = (if params.is_key_frame { RTP_KEY_FRAME_BIT_MASK } else { 0 })
            | RTP_HAS_REF_FRAME_ID_BIT_MASK
            | (if params.has_new_playout_delay { 1 } else { 0 });
        writer.write_u8(flags_and_ext_count)?;
        writer.write_u8(params.truncated_frame_id)?;
        writer.write_u16_be(params.packet_id)?;
        writer.write_u16_be(params.max_packet_id)?;
        writer.write_u8(params.truncated_referenced_frame_id)?;

        // Optional Adaptive Latency extension (4 bytes).
        if params.has_new_playout_delay {
            let ext_header = (u16::from(ADAPTIVE_LATENCY_RTP_EXTENSION_TYPE)
                << NUM_EXTENSION_DATA_SIZE_FIELD_BITS)
                | u16::try_from(std::mem::size_of::<u16>())
                    .map_err(|_| WriteError::InvalidArgument)?;
            writer.write_u16_be(ext_header)?;
            writer.write_u16_be(params.new_playout_delay_ms)?;
        }

        // Payload bytes.
        writer.write_bytes(payload)?;
        Ok(())
    })();

    if res.is_ok() { writer.offset() } else { 0 }
}

/// Serializes an RTCP Sender Report packet (with optional Report Block) into
/// `out`. Returns the number of bytes written (28 or 52), or 0 on invalid
/// parameters or insufficient output capacity.
pub fn build_sender_report_packet(
    sender_ssrc: u32,
    report: &ffi::WireSenderReport,
    out: &mut [u8],
) -> usize {
    let report_count = if report.has_report_block { 1u8 } else { 0u8 };
    let payload_size =
        RTCP_SENDER_REPORT_SIZE + if report.has_report_block { RTCP_REPORT_BLOCK_SIZE } else { 0 };

    let mut writer = Writer::new(out);
    let res = (|| -> Result<(), WriteError> {
        write_rtcp_common_header(
            &mut writer,
            RtcpPacketType::SenderReport,
            report_count,
            payload_size,
        )?;
        writer.write_u32_be(sender_ssrc)?;
        writer.write_u64_be(report.ntp_timestamp)?;
        writer.write_u32_be(report.truncated_rtp_timestamp)?;
        writer.write_u32_be(report.send_packet_count)?;
        writer.write_u32_be(report.send_octet_count)?;
        if report.has_report_block {
            write_rtcp_report_block(&mut writer, &report.report_block)?;
        }
        Ok(())
    })();

    if res.is_ok() { writer.offset() } else { 0 }
}
