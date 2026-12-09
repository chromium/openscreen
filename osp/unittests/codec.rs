// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Tests for the CBOR and VarUint codecs.

use osp::cbor::{CborError, CborReader, CborWriter, MajorType};
use osp::varuint::{decode_varuint, encode_varuint, MessageType, VarUintError, MAX_VARUINT};
use rust_gtest_interop::prelude::*;
use std::error::Error;

#[gtest(OspTest, VarUintBoundariesRoundtrip)]
fn test_varuint_boundaries() {
    let cases = [
        (0_u64, 1_usize),
        (10, 1),
        (63, 1),
        (64, 2),
        (115, 2),
        (1005, 2),
        (16_383, 2),
        (16_384, 4),
        (1_073_741_823, 4),
        (1_073_741_824, 8),
        (MAX_VARUINT, 8),
    ];
    for (v, expected_len) in cases {
        let mut buf = Vec::new();
        let n = encode_varuint(v, &mut buf).expect("valid varuint");
        expect_eq!(n, expected_len);
        let (decoded, consumed) = decode_varuint(&buf).expect("decodes");
        expect_eq!(decoded, v);
        expect_eq!(consumed, expected_len);
    }
}

// The sample encodings from RFC 9000 Appendix A.1.
#[gtest(OspTest, VarUintDecodesRfc9000Examples)]
fn test_varuint_decodes_rfc9000_examples() {
    expect_eq!(
        decode_varuint(&[0xc2, 0x19, 0x7c, 0x5e, 0xff, 0x14, 0xe8, 0x8c]),
        Ok((151_288_809_941_952_652, 8))
    );
    expect_eq!(decode_varuint(&[0x9d, 0x7f, 0x3e, 0x7d]), Ok((494_878_333, 4)));
    expect_eq!(decode_varuint(&[0x7b, 0xbd]), Ok((15_293, 2)));
    expect_eq!(decode_varuint(&[0x25]), Ok((37, 1)));
    // A value may use a longer encoding than it needs.
    expect_eq!(decode_varuint(&[0x40, 0x25]), Ok((37, 2)));
    // Only the first integer is consumed.
    expect_eq!(decode_varuint(&[0x25, 0xff]), Ok((37, 1)));
}

#[gtest(OspTest, VarUintRejectsOverflowAndTruncation)]
fn test_varuint_rejects_overflow_and_truncation() {
    let mut buf = Vec::new();
    expect_eq!(encode_varuint(MAX_VARUINT + 1, &mut buf), Err(VarUintError::Overflow));
    expect_true!(buf.is_empty());

    expect_eq!(decode_varuint(&[]), Err(VarUintError::Incomplete));
    expect_eq!(decode_varuint(&[0x40]), Err(VarUintError::Incomplete));
    expect_eq!(decode_varuint(&[0x80, 0, 0]), Err(VarUintError::Incomplete));
    expect_eq!(decode_varuint(&[0xc0, 0, 0, 0, 0, 0, 0]), Err(VarUintError::Incomplete));
}

#[gtest(OspTest, MessageTypeConvertsFromTypeKey)]
fn test_message_type_converts_from_type_key() {
    expect_eq!(MessageType::try_from(10), Ok(MessageType::AgentInfoRequest));
    expect_eq!(MessageType::try_from(24), Ok(MessageType::DataFrame));
    expect_eq!(MessageType::try_from(132), Ok(MessageType::StreamingSessionReceiverStatsEvent));
    expect_eq!(MessageType::try_from(1005), Ok(MessageType::AuthSpake2Handshake));
    expect_eq!(MessageType::AuthStatus as u64, 1004);

    for unknown in [0, 9, 25, 111, 112, 1002, MAX_VARUINT] {
        expect_eq!(MessageType::try_from(unknown), Err(VarUintError::UnknownMessageType(unknown)));
    }
}

#[gtest(OspTest, CborRoundtripsNestedValues)]
fn test_cbor_roundtrips_nested_values() {
    let mut w = CborWriter::new();
    w.write_map_header(3);
    w.write_uint(0);
    w.write_str("living-room");
    w.write_uint(1);
    w.write_array_header(2);
    w.write_int(-7);
    w.write_bool(true);
    w.write_uint(100);
    w.write_bytes(&[0xde, 0xad]);
    let bytes = w.into_bytes();

    let mut r = CborReader::new(&bytes);
    expect_eq!(r.read_map_header(), Ok(3));
    expect_eq!(r.read_uint(), Ok(0));
    expect_eq!(r.read_str().as_deref(), Ok("living-room"));
    expect_eq!(r.read_uint(), Ok(1));
    expect_eq!(r.read_array_header(), Ok(2));
    expect_eq!(r.read_int(), Ok(-7));
    expect_eq!(r.read_bool(), Ok(true));
    expect_eq!(r.read_uint(), Ok(100));
    expect_eq!(r.read_bytes(), Ok(vec![0xde, 0xad]));
    expect_eq!(r.position(), bytes.len());

    let mut skipper = CborReader::new(&bytes);
    expect_eq!(skipper.skip_value(), Ok(()));
    expect_eq!(skipper.position(), bytes.len());
}

#[gtest(OspTest, CborReportsTruncatedInput)]
fn test_cbor_reports_truncated_input() {
    let mut w = CborWriter::new();
    w.write_bytes(&[1, 2, 3, 4]);
    let bytes = w.into_bytes();
    let mut r = CborReader::new(&bytes[..bytes.len() - 1]);
    expect_eq!(r.read_bytes(), Err(CborError::Incomplete));
}

#[gtest(OspTest, CborWriterUsesShortestHead)]
fn test_cbor_writer_uses_shortest_head() {
    let cases: [(u64, &[u8]); 7] = [
        (0, &[0x00]),
        (23, &[0x17]),
        (24, &[0x18, 0x18]),
        (255, &[0x18, 0xff]),
        (256, &[0x19, 0x01, 0x00]),
        (65_536, &[0x1a, 0x00, 0x01, 0x00, 0x00]),
        (1 << 32, &[0x1b, 0, 0, 0, 1, 0, 0, 0, 0]),
    ];
    for (value, expected) in cases {
        let mut w = CborWriter::new();
        w.write_uint(value);
        let bytes = w.into_bytes();
        expect_eq!(bytes.as_slice(), expected);
        expect_eq!(CborReader::new(&bytes).read_uint(), Ok(value));
    }
}

#[gtest(OspTest, CborIntBoundaries)]
fn test_cbor_int_boundaries() {
    let mut w = CborWriter::new();
    w.write_int(-1);
    w.write_int(i64::MIN);
    w.write_int(i64::MAX);
    w.write_bool(false);
    let bytes = w.into_bytes();
    expect_eq!(bytes[0], 0x20);
    expect_eq!(bytes[1..10].to_vec(), vec![0x3b, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff]);

    let mut r = CborReader::new(&bytes);
    expect_eq!(r.read_int(), Ok(-1));
    expect_eq!(r.read_int(), Ok(i64::MIN));
    expect_eq!(r.read_int(), Ok(i64::MAX));
    expect_eq!(r.read_bool(), Ok(false));
    expect_eq!(r.position(), bytes.len());

    // 2^63 fits a uint but not an int.
    let too_big = [0x1b, 0x80, 0, 0, 0, 0, 0, 0, 0];
    expect_eq!(CborReader::new(&too_big).read_int(), Err(CborError::Malformed));
    expect_eq!(CborReader::new(&too_big).read_uint(), Ok(1 << 63));
    // -2^63 - 1 is below `i64::MIN`.
    let too_small = [0x3b, 0x80, 0, 0, 0, 0, 0, 0, 0];
    expect_eq!(CborReader::new(&too_small).read_int(), Err(CborError::Malformed));
    // A negative integer is not a uint.
    expect_eq!(CborReader::new(&[0x20]).read_uint(), Err(CborError::Malformed));
}

#[gtest(OspTest, CborReadsFloats)]
fn test_cbor_reads_floats() {
    let mut w = CborWriter::new();
    w.write_f64(1.5);
    let bytes = w.into_bytes();
    expect_eq!(bytes, vec![0xfb, 0x3f, 0xf8, 0, 0, 0, 0, 0, 0]);
    let mut r = CborReader::new(&bytes);
    expect_eq!(r.read_f64(), Ok(1.5));
    expect_eq!(r.position(), bytes.len());

    // Single precision.
    expect_eq!(CborReader::new(&[0xfa, 0x3f, 0xc0, 0x00, 0x00]).read_f64(), Ok(1.5));

    // Half precision: normal, smallest subnormal, largest finite, infinities.
    expect_eq!(CborReader::new(&[0xf9, 0x3e, 0x00]).read_f64(), Ok(1.5));
    expect_eq!(CborReader::new(&[0xf9, 0xc0, 0x00]).read_f64(), Ok(-2.0));
    expect_eq!(CborReader::new(&[0xf9, 0x00, 0x01]).read_f64(), Ok(2.0_f64.powi(-24)));
    expect_eq!(CborReader::new(&[0xf9, 0x7b, 0xff]).read_f64(), Ok(65504.0));
    expect_eq!(CborReader::new(&[0xf9, 0x7c, 0x00]).read_f64(), Ok(f64::INFINITY));
    expect_eq!(CborReader::new(&[0xf9, 0xfc, 0x00]).read_f64(), Ok(f64::NEG_INFINITY));
    let nan = CborReader::new(&[0xf9, 0x7e, 0x00]).read_f64().expect("decodes");
    expect_true!(nan.is_nan());
    let negative_zero = CborReader::new(&[0xf9, 0x80, 0x00]).read_f64().expect("decodes");
    expect_eq!(negative_zero, 0.0);
    expect_true!(negative_zero.is_sign_negative());

    // A truncated float and a non-number.
    expect_eq!(CborReader::new(&[0xf9, 0x3e]).read_f64(), Err(CborError::Incomplete));
    expect_eq!(CborReader::new(&[0xf5]).read_f64(), Err(CborError::Malformed));
}

#[gtest(OspTest, CborReadsExactIntegersAsFloats)]
fn test_cbor_reads_exact_integers_as_floats() {
    expect_eq!(CborReader::new(&[0x01]).read_f64(), Ok(1.0));
    expect_eq!(CborReader::new(&[0x20]).read_f64(), Ok(-1.0));

    // 2^53 and -2^53 are the last integers with an exact `f64` value.
    let max = [0x1b, 0x00, 0x20, 0, 0, 0, 0, 0, 0];
    expect_eq!(CborReader::new(&max).read_f64(), Ok(9_007_199_254_740_992.0));
    let min = [0x3b, 0x00, 0x1f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff];
    expect_eq!(CborReader::new(&min).read_f64(), Ok(-9_007_199_254_740_992.0));

    let above_max = [0x1b, 0x00, 0x20, 0, 0, 0, 0, 0, 1];
    let below_min = [0x3b, 0x00, 0x20, 0, 0, 0, 0, 0, 0];
    for input in [above_max, below_min] {
        let mut r = CborReader::new(&input);
        expect_eq!(r.read_f64(), Err(CborError::Malformed));
        expect_eq!(r.position(), 0);
    }
}

#[gtest(OspTest, CborReaderEnforcesLengthLimits)]
fn test_cbor_reader_enforces_length_limits() {
    // 65,536 elements is the largest collection.
    expect_eq!(CborReader::new(&[0x9a, 0, 1, 0, 0]).read_array_header(), Ok(65_536));
    expect_eq!(
        CborReader::new(&[0x9a, 0, 1, 0, 1]).read_array_header(),
        Err(CborError::LimitExceeded)
    );
    expect_eq!(CborReader::new(&[0xba, 0, 1, 0, 0]).read_map_header(), Ok(65_536));
    expect_eq!(
        CborReader::new(&[0xba, 0, 1, 0, 1]).read_map_header(),
        Err(CborError::LimitExceeded)
    );

    // 64 MiB is the largest string. A string of that size with no body is
    // incomplete, and one byte more is over the limit.
    expect_eq!(CborReader::new(&[0x5a, 4, 0, 0, 0]).read_bytes(), Err(CborError::Incomplete));
    expect_eq!(CborReader::new(&[0x5a, 4, 0, 0, 1]).read_bytes(), Err(CborError::LimitExceeded));
    expect_eq!(CborReader::new(&[0x7a, 4, 0, 0, 0]).read_str(), Err(CborError::Incomplete));
    expect_eq!(CborReader::new(&[0x7a, 4, 0, 0, 1]).read_str(), Err(CborError::LimitExceeded));
    expect_eq!(CborReader::new(&[0x5a, 4, 0, 0, 1]).skip_value(), Err(CborError::LimitExceeded));
    expect_eq!(CborReader::new(&[0x9a, 0, 1, 0, 1]).skip_value(), Err(CborError::LimitExceeded));
    expect_eq!(
        CborReader::new(&[0x5b, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff]).read_bytes(),
        Err(CborError::LimitExceeded)
    );
}

#[gtest(OspTest, CborSkipValueBoundsNestingDepth)]
fn test_cbor_skip_value_bounds_nesting_depth() {
    // `0x81` opens a one-element array. Sixteen levels is the limit, whatever
    // the innermost array holds.
    let mut at_limit_empty = vec![0x81; 15];
    at_limit_empty.push(0x80);
    let mut at_limit_uint = vec![0x81; 16];
    at_limit_uint.push(0x00);
    for input in [at_limit_empty, at_limit_uint] {
        let mut r = CborReader::new(&input);
        expect_eq!(r.skip_value(), Ok(()));
        expect_eq!(r.position(), input.len());
    }

    let mut over_limit_empty = vec![0x81; 16];
    over_limit_empty.push(0x80);
    let mut over_limit_uint = vec![0x81; 17];
    over_limit_uint.push(0x00);
    // `0xa1 0x00` opens a one-entry map with key 0, and `0xc1` is a tag. Both
    // count as a level.
    let mut over_limit_maps = [0xa1, 0x00].repeat(17);
    over_limit_maps.push(0x00);
    let mut over_limit_tags = vec![0xc1; 17];
    over_limit_tags.push(0x00);
    for input in [over_limit_empty, over_limit_uint, over_limit_maps, over_limit_tags] {
        let mut r = CborReader::new(&input);
        expect_eq!(r.skip_value(), Err(CborError::LimitExceeded));
        expect_eq!(r.position(), 0);
    }
}

#[gtest(OspTest, CborSkipsTagsAndSimpleValues)]
fn test_cbor_skips_tags_and_simple_values() {
    let cases: [&[u8]; 8] = [
        &[0xf6],                               // null
        &[0xf7],                               // undefined
        &[0xf8, 0x20],                         // simple(32)
        &[0xf9, 0x3e, 0x00],                   // half float
        &[0xfa, 0x3f, 0xc0, 0x00, 0x00],       // single float
        &[0xfb, 0x3f, 0xf8, 0, 0, 0, 0, 0, 0], // double float
        &[0xc1, 0x1a, 0x51, 0x4b, 0x67, 0xb0], // tag 1 on a uint
        &[0xa1, 0x00, 0x82, 0x61, 0x61, 0x40], // {0: ["a", h'']}
    ];
    for input in cases {
        let mut r = CborReader::new(input);
        expect_eq!(r.skip_value(), Ok(()));
        expect_eq!(r.position(), input.len());
    }
}

#[gtest(OspTest, CborRejectsMalformedHeads)]
fn test_cbor_rejects_malformed_heads() {
    // Indefinite-length strings, arrays, and maps, a stray break, the reserved
    // additional information values, and a two-byte simple value below 32.
    let cases: [&[u8]; 9] = [
        &[0x5f, 0x41, 0x00, 0xff],
        &[0x7f, 0x61, 0x61, 0xff],
        &[0x9f, 0x00, 0xff],
        &[0xbf, 0x00, 0x00, 0xff],
        &[0xff],
        &[0x1c, 0x00],
        &[0x1d, 0x00],
        &[0x1e, 0x00],
        &[0xf8, 0x1f],
    ];
    for input in cases {
        let mut r = CborReader::new(input);
        expect_eq!(r.skip_value(), Err(CborError::Malformed));
        expect_eq!(r.position(), 0);
    }

    expect_eq!(CborReader::new(&[0x9f]).read_array_header(), Err(CborError::Malformed));
    expect_eq!(CborReader::new(&[0xbf]).read_map_header(), Err(CborError::Malformed));
    expect_eq!(CborReader::new(&[0x5f]).read_bytes(), Err(CborError::Malformed));
    expect_eq!(CborReader::new(&[0x7f]).read_str(), Err(CborError::Malformed));
    // Invalid UTF-8 in a text string.
    expect_eq!(CborReader::new(&[0x62, 0xff, 0xfe]).read_str(), Err(CborError::Malformed));
}

#[gtest(OspTest, CborErrorsLeaveCursorUnchanged)]
fn test_cbor_errors_leave_cursor_unchanged() {
    // h'0001' followed by true. Reading the wrong type must not consume the
    // head, so the value can still be skipped as a whole.
    let input = [0x42, 0x00, 0x01, 0xf5];
    let mut r = CborReader::new(&input);
    expect_eq!(r.read_uint(), Err(CborError::Malformed));
    expect_eq!(r.read_int(), Err(CborError::Malformed));
    expect_eq!(r.read_str(), Err(CborError::Malformed));
    expect_eq!(r.read_array_header(), Err(CborError::Malformed));
    expect_eq!(r.read_map_header(), Err(CborError::Malformed));
    expect_eq!(r.read_bool(), Err(CborError::Malformed));
    expect_eq!(r.read_f64(), Err(CborError::Malformed));
    expect_eq!(r.position(), 0);
    expect_eq!(r.peek_major(), Ok(MajorType::Bytes));
    expect_eq!(r.skip_value(), Ok(()));
    expect_eq!(r.position(), 3);
    expect_eq!(r.read_bool(), Ok(true));
    expect_eq!(r.position(), input.len());
    expect_eq!(r.peek_major(), Err(CborError::Incomplete));
    expect_eq!(r.read_bool(), Err(CborError::Incomplete));

    // A float is not a bool, and the failed read leaves the float readable.
    let float = [0xfb, 0x3f, 0xf8, 0, 0, 0, 0, 0, 0];
    let mut r = CborReader::new(&float);
    expect_eq!(r.read_bool(), Err(CborError::Malformed));
    expect_eq!(r.position(), 0);
    expect_eq!(r.read_f64(), Ok(1.5));

    // Truncated in the head, in the body, and inside a container.
    let truncated: [&[u8]; 5] = [
        &[0x19, 0x01],
        &[0x44, 0x01, 0x02, 0x03],
        &[0x64, 0x61, 0x62, 0x63],
        &[0x82, 0x00],
        &[0xa1, 0x00],
    ];
    for input in truncated {
        let mut r = CborReader::new(input);
        expect_eq!(r.skip_value(), Err(CborError::Incomplete));
        expect_eq!(r.position(), 0);
    }
    let mut r = CborReader::new(&[0x44, 0x01, 0x02, 0x03]);
    expect_eq!(r.read_bytes_slice(), Err(CborError::Incomplete));
    expect_eq!(r.position(), 0);
    let mut r = CborReader::new(&[0x64, 0x61, 0x62, 0x63]);
    expect_eq!(r.read_str(), Err(CborError::Incomplete));
    expect_eq!(r.position(), 0);

    // Invalid UTF-8 and an out-of-range integer fail after the whole item was
    // parsed.
    let mut r = CborReader::new(&[0x62, 0xff, 0xfe]);
    expect_eq!(r.read_str(), Err(CborError::Malformed));
    expect_eq!(r.position(), 0);
    let mut r = CborReader::new(&[0x1b, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff]);
    expect_eq!(r.read_int(), Err(CborError::Malformed));
    expect_eq!(r.position(), 0);
}

#[gtest(OspTest, CborErrorTraitsAndBorrowedStringRead)]
fn test_cbor_error_traits_and_borrowed_string_read() {
    let var_err = VarUintError::UnknownMessageType(42);
    expect_true!(var_err.to_string().contains("42"));
    expect_true!(CborError::from(VarUintError::Incomplete) == CborError::Incomplete);

    let cbor_err = CborError::from(var_err);
    expect_true!(cbor_err.to_string().contains("42"));
    expect_true!(cbor_err.source().is_some());

    let mut w = CborWriter::from_vec(vec![0x0a]);
    w.write_str("osp");
    let wire = w.into_bytes();
    expect_eq!(wire, vec![0x0a, 0x63, b'o', b's', b'p']);

    let mut r = CborReader::new(&wire[1..]);
    expect_eq!(r.peek_major(), Ok(MajorType::Text));
    expect_eq!(r.read_str_slice(), Ok("osp"));
    expect_eq!(r.position(), wire.len() - 1);
}
