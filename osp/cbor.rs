// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Self-contained, zero-dependency RFC 8949 CBOR encoder and streaming decoder
//! for W3C OSP.
//!
//! Replaces Open Screen's legacy `tools/cddl` C++ code generator and
//! `third_party/tinycbor` with `#[forbid(unsafe_code)]` Rust. Supports
//! definite-length unsigned/signed integers, byte strings, UTF-8 text strings,
//! arrays, integer-keyed maps, booleans, and IEEE-754 floats, while tracking
//! exact cursor offsets so back-to-back messages in a QUIC stream demux
//! cleanly.
//!
//! The reader treats its input as untrusted and enforces the limits below. The
//! writer trusts its caller and enforces none of them.

#![forbid(unsafe_code)]

use osp_varuint::VarUintError;
use std::error::Error;
use std::fmt;
use std::str;

const _: () = {
    assert!(
        std::mem::size_of::<usize>() <= std::mem::size_of::<u64>(),
        "Ensure `usize as u64` casts below are non-truncating.",
    );
};

/// Most arrays, maps, and tags that `CborReader::skip_value` descends through
/// before it gives up. Typed decoders call the `read_*` methods in a fixed
/// order that follows the CDDL, so their depth is bounded by their own shape.
const MAX_CBOR_NESTING_DEPTH: usize = 16;
/// Largest array or map length the reader accepts.
const MAX_CBOR_COLLECTION_LEN: usize = 65_536;
/// Largest byte or text string the reader accepts.
///
/// Large enough for a full-resolution Ultra HDR still in one `data-frame`. The
/// per-stream `MessageDemuxer` limit bounds how much memory a peer can make a
/// receiver buffer.
const MAX_CBOR_BYTES_ITEM_LEN: usize = 64 * 1024 * 1024;
/// Largest integer magnitude that `CborReader::read_f64` converts to a float.
/// Every integer up to `2^53` has an exact `f64` value.
const MAX_EXACT_F64_INT: u64 = 1 << 53;

/// Bitmask for the 5-bit additional-information field of a CBOR header byte
/// (RFC 8949 Section 3).
const ADDL_INFO_MASK: u8 = 0x1f;
/// Largest argument or simple value encoded directly in the 5-bit header field.
const ADDL_INFO_DIRECT_MAX: u8 = 23;
/// Additional-information values indicating 1-, 2-, 4-, or 8-byte payloads
/// following the header byte (arguments for major types 0-6, or simple/float
/// values for major type 7).
const ADDL_INFO_1_BYTE: u8 = 24;
const ADDL_INFO_2_BYTES: u8 = 25;
const ADDL_INFO_4_BYTES: u8 = 26;
const ADDL_INFO_8_BYTES: u8 = 27;

/// CBOR major type 7 header bytes for booleans and 64-bit IEEE-754 floats
/// (RFC 8949 Section 3.3).
const CBOR_FALSE: u8 = 0xf4;
const CBOR_TRUE: u8 = 0xf5;
const CBOR_FLOAT64: u8 = 0xfb;

/// RFC 8949 Section 3 major type of an encoded CBOR data item.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
#[repr(u8)]
pub enum MajorType {
    Unsigned = 0,
    Negative = 1,
    Bytes = 2,
    Text = 3,
    Array = 4,
    Map = 5,
    Tag = 6,
    SimpleOrFloat = 7,
}

impl MajorType {
    const fn from_header_byte(byte: u8) -> Self {
        match byte >> 5 {
            0 => Self::Unsigned,
            1 => Self::Negative,
            2 => Self::Bytes,
            3 => Self::Text,
            4 => Self::Array,
            5 => Self::Map,
            6 => Self::Tag,
            7 => Self::SimpleOrFloat,
            // A `u8` shifted right by 5 bits is always in `0..=7`.
            8.. => unreachable!(),
        }
    }

    const fn wire_bits(self) -> u8 {
        self as u8
    }
}

/// Errors returned while encoding, decoding, or demuxing W3C OSP CBOR messages.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub enum CborError {
    /// Input slice ended before a complete CBOR item or header was available.
    Incomplete,
    /// Invalid RFC 9000 `VarUint` message type header.
    VarUint(VarUintError),
    /// Malformed CBOR encoding, unexpected major type, invalid UTF-8, or
    /// missing required CDDL key.
    Malformed,
    /// Nesting depth, collection length, or string length exceeded protocol
    /// safety bounds.
    LimitExceeded,
}

impl fmt::Display for CborError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Incomplete => f.write_str("incomplete CBOR input"),
            Self::VarUint(err) => write!(f, "invalid OSP message header: {err}"),
            Self::Malformed => f.write_str("malformed CBOR item"),
            Self::LimitExceeded => f.write_str("CBOR safety limit exceeded"),
        }
    }
}

impl Error for CborError {
    fn source(&self) -> Option<&(dyn Error + 'static)> {
        match self {
            Self::VarUint(err) => Some(err),
            Self::Incomplete | Self::Malformed | Self::LimitExceeded => None,
        }
    }
}

impl From<VarUintError> for CborError {
    fn from(err: VarUintError) -> Self {
        match err {
            VarUintError::Incomplete => Self::Incomplete,
            VarUintError::Overflow | VarUintError::UnknownMessageType(_) => Self::VarUint(err),
            _ => Self::VarUint(err),
        }
    }
}

/// RFC 8949 definite-length CBOR writer.
///
/// Integers and lengths use the shortest head. Floats are always written as
/// 64-bit, so the output is not RFC 8949 Section 4.2 deterministic encoding.
#[derive(Debug, Default)]
#[must_use]
pub struct CborWriter {
    buf: Vec<u8>,
}

impl CborWriter {
    pub fn new() -> Self {
        Self { buf: Vec::new() }
    }

    pub fn with_capacity(cap: usize) -> Self {
        Self { buf: Vec::with_capacity(cap) }
    }

    /// Creates a writer that appends CBOR items onto an existing byte buffer.
    pub fn from_vec(buf: Vec<u8>) -> Self {
        Self { buf }
    }

    #[must_use]
    pub fn into_bytes(self) -> Vec<u8> {
        self.buf
    }

    pub fn write_uint(&mut self, val: u64) {
        self.write_type_and_arg(MajorType::Unsigned, val);
    }

    pub fn write_int(&mut self, val: i64) {
        if val >= 0 {
            self.write_type_and_arg(MajorType::Unsigned, val.unsigned_abs());
        } else {
            // CBOR major type 1 encodes `-1 - n`, so `n = (-val) - 1 =
            // val.unsigned_abs() - 1`.
            self.write_type_and_arg(MajorType::Negative, val.unsigned_abs() - 1);
        }
    }

    pub fn write_bytes(&mut self, bytes: &[u8]) {
        self.write_type_and_arg(MajorType::Bytes, bytes.len() as u64);
        self.buf.extend_from_slice(bytes);
    }

    pub fn write_str(&mut self, s: &str) {
        self.write_type_and_arg(MajorType::Text, s.len() as u64);
        self.buf.extend_from_slice(s.as_bytes());
    }

    pub fn write_array_header(&mut self, len: usize) {
        self.write_type_and_arg(MajorType::Array, len as u64);
    }

    pub fn write_map_header(&mut self, len: usize) {
        self.write_type_and_arg(MajorType::Map, len as u64);
    }

    pub fn write_bool(&mut self, b: bool) {
        self.buf.push(if b { CBOR_TRUE } else { CBOR_FALSE });
    }

    pub fn write_f64(&mut self, val: f64) {
        self.buf.push(CBOR_FLOAT64);
        self.buf.extend_from_slice(&val.to_bits().to_be_bytes());
    }

    fn write_type_and_arg(&mut self, major: MajorType, arg: u64) {
        let hi = major.wire_bits() << 5;
        if let Ok(arg_u8) = u8::try_from(arg) {
            if arg_u8 <= ADDL_INFO_DIRECT_MAX {
                self.buf.push(hi | arg_u8);
            } else {
                self.buf.push(hi | ADDL_INFO_1_BYTE);
                self.buf.push(arg_u8);
            }
        } else if let Ok(arg_u16) = u16::try_from(arg) {
            self.buf.push(hi | ADDL_INFO_2_BYTES);
            self.buf.extend_from_slice(&arg_u16.to_be_bytes());
        } else if let Ok(arg_u32) = u32::try_from(arg) {
            self.buf.push(hi | ADDL_INFO_4_BYTES);
            self.buf.extend_from_slice(&arg_u32.to_be_bytes());
        } else {
            self.buf.push(hi | ADDL_INFO_8_BYTES);
            self.buf.extend_from_slice(&arg.to_be_bytes());
        }
    }
}

/// Streaming RFC 8949 definite-length CBOR cursor reader.
///
/// A method that returns an error leaves the cursor where it was before the
/// call. `position()` therefore always points at an item boundary, and the
/// caller can retry with more input or call `skip_value()` instead.
#[must_use]
pub struct CborReader<'a> {
    input: &'a [u8],
    pos: usize,
}

impl<'a> CborReader<'a> {
    pub fn new(input: &'a [u8]) -> Self {
        Self { input, pos: 0 }
    }

    #[must_use]
    pub fn position(&self) -> usize {
        self.pos
    }

    pub fn peek_major(&self) -> Result<MajorType, CborError> {
        let b = *self.input.get(self.pos).ok_or(CborError::Incomplete)?;
        Ok(MajorType::from_header_byte(b))
    }

    pub fn read_uint(&mut self) -> Result<u64, CborError> {
        self.transact(|r| {
            let (major, arg) = r.read_type_and_arg()?;
            if major != MajorType::Unsigned {
                return Err(CborError::Malformed);
            }
            Ok(arg)
        })
    }

    pub fn read_int(&mut self) -> Result<i64, CborError> {
        self.transact(|r| {
            let (major, arg) = r.read_type_and_arg()?;
            match major {
                MajorType::Unsigned => i64::try_from(arg).map_err(|_| CborError::Malformed),
                // CBOR major type 1 encodes `-1 - arg`, which equals `!i64` for `arg <= i64::MAX`.
                MajorType::Negative => {
                    i64::try_from(arg).map(|n| !n).map_err(|_| CborError::Malformed)
                }
                _ => Err(CborError::Malformed),
            }
        })
    }

    pub fn read_bytes(&mut self) -> Result<Vec<u8>, CborError> {
        let slice = self.read_bytes_slice()?;
        Ok(slice.to_vec())
    }

    pub fn read_bytes_slice(&mut self) -> Result<&'a [u8], CborError> {
        self.transact(|r| {
            let len = r.read_len(MajorType::Bytes, MAX_CBOR_BYTES_ITEM_LEN)?;
            r.take(len)
        })
    }

    pub fn read_str_slice(&mut self) -> Result<&'a str, CborError> {
        self.transact(|r| {
            let len = r.read_len(MajorType::Text, MAX_CBOR_BYTES_ITEM_LEN)?;
            let bytes = r.take(len)?;
            str::from_utf8(bytes).map_err(|_| CborError::Malformed)
        })
    }

    pub fn read_str(&mut self) -> Result<String, CborError> {
        self.read_str_slice().map(str::to_owned)
    }

    pub fn read_array_header(&mut self) -> Result<usize, CborError> {
        self.transact(|r| r.read_len(MajorType::Array, MAX_CBOR_COLLECTION_LEN))
    }

    pub fn read_map_header(&mut self) -> Result<usize, CborError> {
        self.transact(|r| r.read_len(MajorType::Map, MAX_CBOR_COLLECTION_LEN))
    }

    pub fn read_bool(&mut self) -> Result<bool, CborError> {
        let b = *self.input.get(self.pos).ok_or(CborError::Incomplete)?;
        let val = match b {
            CBOR_FALSE => false,
            CBOR_TRUE => true,
            _ => return Err(CborError::Malformed),
        };
        self.pos += 1;
        Ok(val)
    }

    /// Reads a half, single, or double precision float.
    ///
    /// Also accepts an integer, because generic CBOR encoders write a float
    /// with an integral value as an integer. An integer whose magnitude is
    /// above `2^53` has no exact `f64` value and is rejected.
    pub fn read_f64(&mut self) -> Result<f64, CborError> {
        self.transact(|r| {
            let (major, info) = r.read_major_and_info()?;
            match (major, info) {
                (MajorType::Unsigned, _) => {
                    let arg = r.read_arg(info)?;
                    if arg > MAX_EXACT_F64_INT {
                        return Err(CborError::Malformed);
                    }
                    #[allow(
                        clippy::cast_precision_loss,
                        reason = "`arg <= 2^53`, so this conversion is exact"
                    )]
                    let value = arg as f64;
                    Ok(value)
                }
                (MajorType::Negative, _) => {
                    // CBOR major type 1 encodes `-1 - n`.
                    let arg = r.read_arg(info)?;
                    if arg >= MAX_EXACT_F64_INT {
                        return Err(CborError::Malformed);
                    }
                    #[allow(
                        clippy::cast_precision_loss,
                        reason = "`arg < 2^53`, so this conversion is exact"
                    )]
                    let magnitude = arg as f64;
                    Ok(-1.0 - magnitude)
                }
                (MajorType::SimpleOrFloat, ADDL_INFO_2_BYTES) => {
                    Ok(f16_to_f64(u16::from_be_bytes(*r.take_n()?)))
                }
                (MajorType::SimpleOrFloat, ADDL_INFO_4_BYTES) => {
                    Ok(f64::from(f32::from_bits(u32::from_be_bytes(*r.take_n()?))))
                }
                (MajorType::SimpleOrFloat, ADDL_INFO_8_BYTES) => {
                    Ok(f64::from_bits(u64::from_be_bytes(*r.take_n()?)))
                }
                _ => Err(CborError::Malformed),
            }
        })
    }

    /// Skips an unknown CDDL map value for forward compatibility. The value
    /// may nest up to `MAX_CBOR_NESTING_DEPTH` arrays, maps, and tags.
    pub fn skip_value(&mut self) -> Result<(), CborError> {
        self.transact(|r| r.skip_value_depth(0))
    }

    /// Skips one item. `depth` counts the arrays, maps, and tags that enclose
    /// it. May leave the cursor inside the item on error.
    fn skip_value_depth(&mut self, depth: usize) -> Result<(), CborError> {
        let (major, info) = self.read_major_and_info()?;
        match major {
            MajorType::Unsigned | MajorType::Negative => self.read_arg(info).map(|_| ()),
            MajorType::Bytes | MajorType::Text => {
                let len = Self::checked_len(self.read_arg(info)?, MAX_CBOR_BYTES_ITEM_LEN)?;
                self.advance(len)
            }
            MajorType::Array | MajorType::Map | MajorType::Tag => {
                if depth >= MAX_CBOR_NESTING_DEPTH {
                    return Err(CborError::LimitExceeded);
                }
                let arg = self.read_arg(info)?;
                let children = match major {
                    MajorType::Array => Self::checked_len(arg, MAX_CBOR_COLLECTION_LEN)?,
                    // Each map entry is a key and a value.
                    MajorType::Map => Self::checked_len(arg, MAX_CBOR_COLLECTION_LEN)?
                        .checked_mul(2)
                        .ok_or(CborError::LimitExceeded)?,
                    // A tag wraps exactly one item.
                    MajorType::Tag => 1,
                    MajorType::Unsigned
                    | MajorType::Negative
                    | MajorType::Bytes
                    | MajorType::Text
                    | MajorType::SimpleOrFloat => unreachable!(),
                };
                for _ in 0..children {
                    self.skip_value_depth(depth + 1)?;
                }
                Ok(())
            }
            MajorType::SimpleOrFloat => match info {
                0..=ADDL_INFO_DIRECT_MAX => Ok(()),
                ADDL_INFO_1_BYTE => {
                    // RFC 8949 Section 3.3: a two-byte simple value below 32
                    // is not well-formed.
                    let &[val] = self.take_n()?;
                    if val < 32 {
                        return Err(CborError::Malformed);
                    }
                    Ok(())
                }
                ADDL_INFO_2_BYTES => self.advance(2),
                ADDL_INFO_4_BYTES => self.advance(4),
                ADDL_INFO_8_BYTES => self.advance(8),
                _ => Err(CborError::Malformed),
            },
        }
    }

    /// Runs `f` and puts the cursor back where it started if `f` fails.
    fn transact<T>(
        &mut self,
        f: impl FnOnce(&mut Self) -> Result<T, CborError>,
    ) -> Result<T, CborError> {
        let start = self.pos;
        let result = f(self);
        if result.is_err() {
            self.pos = start;
        }
        result
    }

    /// Reads the head of a bytes, text, array, or map item that must have
    /// major type `major`, and returns its argument as a length of at most
    /// `max`.
    fn read_len(&mut self, major: MajorType, max: usize) -> Result<usize, CborError> {
        debug_assert!(matches!(
            major,
            MajorType::Bytes | MajorType::Text | MajorType::Array | MajorType::Map
        ));
        let (actual_major, arg) = self.read_type_and_arg()?;
        if actual_major != major {
            return Err(CborError::Malformed);
        }
        Self::checked_len(arg, max)
    }

    /// Converts a CBOR length argument to `usize` if it does not exceed `max`.
    fn checked_len(arg: u64, max: usize) -> Result<usize, CborError> {
        let len = usize::try_from(arg).map_err(|_| CborError::LimitExceeded)?;
        if len > max {
            return Err(CborError::LimitExceeded);
        }
        Ok(len)
    }

    /// Consumes the next `len` bytes of input.
    fn take(&mut self, len: usize) -> Result<&'a [u8], CborError> {
        let end = self.pos.checked_add(len).ok_or(CborError::LimitExceeded)?;
        let out = self.input.get(self.pos..end).ok_or(CborError::Incomplete)?;
        self.pos = end;
        Ok(out)
    }

    /// Consumes the next `N` bytes of input as a fixed-size array reference.
    fn take_n<const N: usize>(&mut self) -> Result<&'a [u8; N], CborError> {
        let rest = self.input.get(self.pos..).ok_or(CborError::Incomplete)?;
        let out = rest.first_chunk::<N>().ok_or(CborError::Incomplete)?;
        self.pos += N;
        Ok(out)
    }

    /// Consumes and discards the next `len` bytes of input.
    fn advance(&mut self, len: usize) -> Result<(), CborError> {
        self.take(len).map(|_| ())
    }

    /// Consumes the next header byte and splits it into `(major, info)`.
    /// Callers must wrap in `transact` to roll back on error.
    fn read_major_and_info(&mut self) -> Result<(MajorType, u8), CborError> {
        let &[first] = self.take_n()?;
        Ok((MajorType::from_header_byte(first), first & ADDL_INFO_MASK))
    }

    /// Reads the argument for a CBOR head whose additional-information field is
    /// `info`. May leave the cursor inside the head on error; callers must wrap
    /// in `transact`.
    fn read_arg(&mut self, info: u8) -> Result<u64, CborError> {
        match info {
            0..=ADDL_INFO_DIRECT_MAX => Ok(info.into()),
            ADDL_INFO_1_BYTE => {
                let &[b] = self.take_n()?;
                Ok(b.into())
            }
            ADDL_INFO_2_BYTES => Ok(u16::from_be_bytes(*self.take_n()?).into()),
            ADDL_INFO_4_BYTES => Ok(u32::from_be_bytes(*self.take_n()?).into()),
            ADDL_INFO_8_BYTES => Ok(u64::from_be_bytes(*self.take_n()?)),
            _ => Err(CborError::Malformed),
        }
    }

    /// Reads the CBOR head (major type and argument). May leave the cursor
    /// inside the head on error; callers must wrap in `transact`.
    fn read_type_and_arg(&mut self) -> Result<(MajorType, u64), CborError> {
        let (major, info) = self.read_major_and_info()?;
        Ok((major, self.read_arg(info)?))
    }
}

fn f16_to_f64(bits: u16) -> f64 {
    let sign = if (bits & 0x8000) != 0 { -1.0_f64 } else { 1.0_f64 };
    let exp = ((bits >> 10) & 0x1f) as i32;
    let frac = f64::from(bits & 0x03ff);
    if exp == 0 {
        sign * frac * 2.0_f64.powi(-24)
    } else if exp == 31 {
        if frac == 0.0 {
            sign * f64::INFINITY
        } else {
            f64::NAN
        }
    } else {
        sign * (1.0 + frac / 1024.0) * 2.0_f64.powi(exp - 15)
    }
}
