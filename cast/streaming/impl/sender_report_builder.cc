// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/streaming/impl/sender_report_builder.h"

#include "cast/streaming/impl/packet_util.h"
#include "util/osp_logging.h"

#if defined(USE_RUST_RTP_PARSER)
#include <limits>

#include "cast/streaming/impl/rtp_wire.rs.h"
#endif  // defined(USE_RUST_RTP_PARSER)

namespace openscreen::cast {

SenderReportBuilder::SenderReportBuilder(RtcpSession& session,
                                         RtpParserVersion version)
    : session_(session), version_(version) {}

SenderReportBuilder::~SenderReportBuilder() = default;

std::pair<ByteBuffer, StatusReportId> SenderReportBuilder::BuildPacket(
    const RtcpSenderReport& sender_report,
    ByteBuffer buffer) const {
  OSP_CHECK_GE(buffer.size(), kRequiredBufferSize);

  const NtpTimestamp ntp_timestamp =
      session_->ntp_converter().ToNtpTimestamp(sender_report.reference_time);

#if defined(USE_RUST_RTP_PARSER)
  if (version_ == RtpParserVersion::kV2) {
    WireSenderReport wire;
    wire.has_sender_report = true;
    wire.ntp_timestamp = ntp_timestamp;
    wire.truncated_rtp_timestamp = sender_report.rtp_timestamp.lower_32_bits();
    wire.send_packet_count = sender_report.send_packet_count;
    wire.send_octet_count = sender_report.send_octet_count;
    if (sender_report.report_block) {
      const RtcpReportBlock& rb = *sender_report.report_block;
      const int64_t jitter_ticks = rb.jitter / RtpTimeDelta::FromTicks(1);
      OSP_CHECK_GE(jitter_ticks, 0);
      OSP_CHECK_LE(jitter_ticks, int64_t{std::numeric_limits<uint32_t>::max()});
      const int64_t delay_ticks = rb.delay_since_last_report.count();
      OSP_CHECK_GE(delay_ticks, 0);
      OSP_CHECK_LE(delay_ticks, int64_t{std::numeric_limits<uint32_t>::max()});

      wire.has_report_block = true;
      wire.report_block.ssrc = rb.ssrc;
      wire.report_block.packet_fraction_lost_numerator =
          rb.packet_fraction_lost_numerator;
      wire.report_block.cumulative_packets_lost = rb.cumulative_packets_lost;
      wire.report_block.extended_high_sequence_number =
          rb.extended_high_sequence_number;
      wire.report_block.jitter_ticks = static_cast<uint32_t>(jitter_ticks);
      wire.report_block.last_status_report_id = rb.last_status_report_id;
      wire.report_block.delay_since_last_report_ticks =
          static_cast<uint32_t>(delay_ticks);
    }

    const rust::Slice<uint8_t> out_slice(buffer.data(), buffer.size());
    const size_t written =
        build_sender_report_packet(session_->sender_ssrc(), wire, out_slice);
    OSP_CHECK_GT(written, 0u);
    return std::make_pair(ByteBuffer(buffer.data(), written),
                          ToStatusReportId(ntp_timestamp));
  }
#endif  // defined(USE_RUST_RTP_PARSER)

  uint8_t* const packet_begin = buffer.data();

  RtcpCommonHeader header;
  header.packet_type = RtcpPacketType::kSenderReport;
  header.payload_size = kRtcpSenderReportSize;
  if (sender_report.report_block) {
    header.with.report_count = 1;
    header.payload_size += kRtcpReportBlockSize;
  } else {
    header.with.report_count = 0;
  }
  header.AppendFields(buffer);

  AppendField<uint32_t>(session_->sender_ssrc(), buffer);
  AppendField<uint64_t>(ntp_timestamp, buffer);
  AppendField<uint32_t>(sender_report.rtp_timestamp.lower_32_bits(), buffer);
  AppendField<uint32_t>(sender_report.send_packet_count, buffer);
  AppendField<uint32_t>(sender_report.send_octet_count, buffer);
  if (sender_report.report_block) {
    sender_report.report_block->AppendFields(buffer);
  }

  uint8_t* const packet_end = buffer.data();
  return std::make_pair(ByteBuffer(packet_begin, packet_end - packet_begin),
                        ToStatusReportId(ntp_timestamp));
}

Clock::time_point SenderReportBuilder::GetRecentReportTime(
    StatusReportId report_id,
    Clock::time_point on_or_before) const {
  // Assumption: The `report_id` is the middle 32 bits of a 64-bit NtpTimestamp.
  static_assert(ToStatusReportId(NtpTimestamp{0x0192a3b4c5d6e7f8}) ==
                    StatusReportId{0xa3b4c5d6},
                "FIXME: ToStatusReportId() implementation changed.");

  // Compute the maximum possible NtpTimestamp. Then, use its uppermost 16 bits
  // and the 32 bits from the report_id to produce a reconstructed NtpTimestamp.
  const NtpTimestamp max_timestamp =
      session_->ntp_converter().ToNtpTimestamp(on_or_before);
  // max_timestamp: HH......
  //     report_id:     LLLL
  //                ↓↓ ↙↙↙↙
  // reconstructed: HHLLLL00
  NtpTimestamp reconstructed = (max_timestamp & (uint64_t{0xffff} << 48)) |
                               (static_cast<uint64_t>(report_id) << 16);
  //  If the reconstructed timestamp is greater than the maximum one, rollover
  //  of the lower 48 bits occurred. Subtract one from the upper 16 bits to
  //  rectify that.
  if (reconstructed > max_timestamp) {
    reconstructed -= uint64_t{1} << 48;
  }

  return session_->ntp_converter().ToLocalTime(reconstructed);
}

}  // namespace openscreen::cast
