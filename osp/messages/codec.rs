// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Declarative CBOR map and enum codecs for OSP wire messages.

use osp_cbor::{CborError, CborReader, CborWriter};

/// Most elements that a decoder reserves space for before reading them. An
/// array header comes from the peer and may claim up to 65,536 elements, so
/// reserving the claimed length up front would let a few bytes of input
/// allocate a large buffer. The vector still grows to the real length as
/// elements arrive.
pub(crate) const MAX_PREALLOCATED_ITEMS: usize = 64;

/// Encodes `self` into a CBOR stream.
pub(crate) trait CborEncode {
    fn encode_cbor(&self, w: &mut CborWriter);
}

/// Decodes `Self` from a CBOR stream.
// TODO(crbug.com/576544305): Give `CborDecode` a lifetime so that byte and
// text strings can borrow from the input instead of copying, once the frame
// messages that carry large payloads land.
pub(crate) trait CborDecode: Sized {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError>;
}

impl CborEncode for u64 {
    fn encode_cbor(&self, w: &mut CborWriter) {
        w.write_uint(*self);
    }
}

impl CborDecode for u64 {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError> {
        r.read_uint()
    }
}

impl CborEncode for String {
    fn encode_cbor(&self, w: &mut CborWriter) {
        w.write_str(self);
    }
}

impl CborDecode for String {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError> {
        r.read_str()
    }
}

impl<T: CborEncode> CborEncode for Vec<T> {
    fn encode_cbor(&self, w: &mut CborWriter) {
        w.write_array_header(self.len());
        for item in self {
            item.encode_cbor(w);
        }
    }
}

impl<T: CborDecode> CborDecode for Vec<T> {
    fn decode_cbor(r: &mut CborReader<'_>) -> Result<Self, CborError> {
        let len = r.read_array_header()?;
        let mut items = Vec::with_capacity(len.min(MAX_PREALLOCATED_ITEMS));
        for _ in 0..len {
            items.push(T::decode_cbor(r)?);
        }
        Ok(items)
    }
}

/// Codec for CBOR byte strings (`MajorType::Bytes`) stored as `Vec<u8>`.
pub(crate) mod bytes {
    use osp_cbor::{CborError, CborReader, CborWriter};

    pub(crate) fn encode(val: &[u8], w: &mut CborWriter) {
        w.write_bytes(val);
    }

    pub(crate) fn decode(r: &mut CborReader<'_>) -> Result<Vec<u8>, CborError> {
        r.read_bytes()
    }
}

/// Encodes an empty CBOR array (`[]`) for CDDL extension slots.
pub(crate) fn write_empty_array(w: &mut CborWriter) {
    w.write_array_header(0);
}

/// Defines a `#[repr(u64)]` wire enum with `CborEncode`, `CborDecode`, and
/// `from_u64`.
macro_rules! cbor_enum {
    (
        $(#[$meta:meta])*
        $vis:vis enum $name:ident {
            $( $(#[$vmeta:meta])* $variant:ident = $val:expr ),* $(,)?
        } fallback $fallback:ident
    ) => {
        $(#[$meta])*
        #[derive(Debug, Copy, Clone, PartialEq, Eq)]
        #[repr(u64)]
        $vis enum $name {
            $( $(#[$vmeta])* $variant = $val, )*
        }

        impl $name {
            pub(crate) fn from_u64(v: u64) -> Self {
                match v {
                    $( $val => Self::$variant, )*
                    _ => Self::$fallback,
                }
            }
        }

        impl crate::codec::CborEncode for $name {
            fn encode_cbor(&self, w: &mut osp_cbor::CborWriter) {
                w.write_uint(*self as u64);
            }
        }

        impl crate::codec::CborDecode for $name {
            fn decode_cbor(r: &mut osp_cbor::CborReader<'_>) -> Result<Self, osp_cbor::CborError> {
                r.read_uint().map(Self::from_u64)
            }
        }
    };
    (
        $(#[$meta:meta])*
        $vis:vis enum $name:ident {
            $( $(#[$vmeta:meta])* $variant:ident = $val:expr ),* $(,)?
        }
    ) => {
        $(#[$meta])*
        #[derive(Debug, Copy, Clone, PartialEq, Eq)]
        #[repr(u64)]
        $vis enum $name {
            $( $(#[$vmeta])* $variant = $val, )*
        }

        impl $name {
            pub(crate) fn from_u64(v: u64) -> Result<Self, osp_cbor::CborError> {
                match v {
                    $( $val => Ok(Self::$variant), )*
                    _ => Err(osp_cbor::CborError::Malformed),
                }
            }
        }

        impl crate::codec::CborEncode for $name {
            fn encode_cbor(&self, w: &mut osp_cbor::CborWriter) {
                w.write_uint(*self as u64);
            }
        }

        impl crate::codec::CborDecode for $name {
            fn decode_cbor(r: &mut osp_cbor::CborReader<'_>) -> Result<Self, osp_cbor::CborError> {
                r.read_uint().and_then(Self::from_u64)
            }
        }
    };
}

/// Internal CBOR map encoder/decoder builder shared by `cbor_struct_codec!` and
/// `cbor_messages!`.
macro_rules! __cbor_map_ops {
    // Accumulate per-entry count expressions + write statements across entries.
    (@encode_body ($w:ident) [ $($count_exprs:expr,)* ] [ $($write_stmts:tt)* ]) => {{
        $w.write_map_header([$($count_exprs,)*].into_iter().sum());
        $($write_stmts)*
    }};
    (@encode_body ($w:ident) [ $($cs:expr,)* ] [ $($ws:tt)* ] (emit $k:expr => $ef:path) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@encode_body ($w)
            [ $($cs,)* 1_usize, ]
            [ $($ws)* $w.write_uint($k); $ef($w); ]
            $($rest)*
        );
    };
    (@encode_body ($w:ident) [ $($cs:expr,)* ] [ $($ws:tt)* ] (req $k:expr => $f:ident) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@encode_body ($w)
            [ $($cs,)* 1_usize, ]
            [ $($ws)* $w.write_uint($k); crate::codec::CborEncode::encode_cbor($f, $w); ]
            $($rest)*
        );
    };
    (@encode_body ($w:ident) [ $($cs:expr,)* ] [ $($ws:tt)* ] (req $k:expr => $f:ident, with $($c:ident)::+) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@encode_body ($w)
            [ $($cs,)* 1_usize, ]
            [ $($ws)* $w.write_uint($k); $($c)::+::encode($f, $w); ]
            $($rest)*
        );
    };
    (@encode_body ($w:ident) [ $($cs:expr,)* ] [ $($ws:tt)* ] (req $k:expr => $f:ident, dec $_df:path) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@encode_body ($w)
            [ $($cs,)* 1_usize, ]
            [ $($ws)* $w.write_uint($k); crate::codec::CborEncode::encode_cbor($f, $w); ]
            $($rest)*
        );
    };
    (@encode_body ($w:ident) [ $($cs:expr,)* ] [ $($ws:tt)* ] (default $k:expr => $f:ident = $_d:expr) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@encode_body ($w)
            [ $($cs,)* 1_usize, ]
            [ $($ws)* $w.write_uint($k); crate::codec::CborEncode::encode_cbor($f, $w); ]
            $($rest)*
        );
    };
    (@encode_body ($w:ident) [ $($cs:expr,)* ] [ $($ws:tt)* ] (default $k:expr => $f:ident = $_d:expr, with $($c:ident)::+) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@encode_body ($w)
            [ $($cs,)* 1_usize, ]
            [ $($ws)* $w.write_uint($k); $($c)::+::encode($f, $w); ]
            $($rest)*
        );
    };
    (@encode_body ($w:ident) [ $($cs:expr,)* ] [ $($ws:tt)* ] (default $k:expr => $f:ident = $_d:expr, dec $_df:path) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@encode_body ($w)
            [ $($cs,)* 1_usize, ]
            [ $($ws)* $w.write_uint($k); crate::codec::CborEncode::encode_cbor($f, $w); ]
            $($rest)*
        );
    };

    // Collect bound field identifiers (excluding `emit` entries) and build `$ctor { ... }`.
    (@struct_encode_bind ($this:ident, $w:ident) [ $($fields:ident,)* ] [ $($entries:tt)* ]) => {{
        let Self { $($fields),* } = $this;
        crate::codec::__cbor_map_ops!(@encode_body ($w) [] [] $($entries)*);
    }};
    (@struct_encode_bind ($this:ident, $w:ident) [ $($fields:ident,)* ] [ $($entries:tt)* ] (emit $k:expr => $ef:path) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@struct_encode_bind ($this, $w) [ $($fields,)* ] [ $($entries)* (emit $k => $ef) ] $($rest)*);
    };
    (@struct_encode_bind ($this:ident, $w:ident) [ $($fields:ident,)* ] [ $($entries:tt)* ] ($tag:ident $k:expr => $f:ident $($tail:tt)*) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@struct_encode_bind ($this, $w) [ $($fields,)* $f, ] [ $($entries)* ($tag $k => $f $($tail)*) ] $($rest)*);
    };

    // Accumulate local options, match arms, and struct-literal field initializers.
    (@decode_body ($r:ident) [ $($ctor:ident)::+ ] [ $($inits:tt)* ] [ $($arms:tt)* ] [ $($out:tt)* ]) => {{
        let n = $r.read_map_header()?;
        $($inits)*
        for _ in 0..n {
            match $r.read_uint()? {
                $($arms)*
                _ => $r.skip_value()?,
            }
        }
        Ok($($ctor)::+ {
            $($out)*
        })
    }};
    (@decode_body ($r:ident) [ $($ctor:ident)::+ ] [ $($inits:tt)* ] [ $($arms:tt)* ] [ $($out:tt)* ] (emit $k:expr => $ef:path) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@decode_body ($r) [ $($ctor)::+ ] [ $($inits)* ] [ $($arms)* ] [ $($out)* ] $($rest)*)
    };
    (@decode_body ($r:ident) [ $($ctor:ident)::+ ] [ $($inits:tt)* ] [ $($arms:tt)* ] [ $($out:tt)* ] (req $k:expr => $f:ident) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@decode_body ($r) [ $($ctor)::+ ]
            [ $($inits)* let mut $f = None; ]
            [ $($arms)* $k => $f = Some(crate::codec::CborDecode::decode_cbor($r)?), ]
            [ $($out)* $f: $f.ok_or(osp_cbor::CborError::Malformed)?, ]
            $($rest)*
        )
    };
    (@decode_body ($r:ident) [ $($ctor:ident)::+ ] [ $($inits:tt)* ] [ $($arms:tt)* ] [ $($out:tt)* ] (req $k:expr => $f:ident, with $($c:ident)::+) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@decode_body ($r) [ $($ctor)::+ ]
            [ $($inits)* let mut $f = None; ]
            [ $($arms)* $k => $f = Some($($c)::+::decode($r)?), ]
            [ $($out)* $f: $f.ok_or(osp_cbor::CborError::Malformed)?, ]
            $($rest)*
        )
    };
    (@decode_body ($r:ident) [ $($ctor:ident)::+ ] [ $($inits:tt)* ] [ $($arms:tt)* ] [ $($out:tt)* ] (req $k:expr => $f:ident, dec $df:path) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@decode_body ($r) [ $($ctor)::+ ]
            [ $($inits)* let mut $f = None; ]
            [ $($arms)* $k => $f = Some($df($r)?), ]
            [ $($out)* $f: $f.ok_or(osp_cbor::CborError::Malformed)?, ]
            $($rest)*
        )
    };
    (@decode_body ($r:ident) [ $($ctor:ident)::+ ] [ $($inits:tt)* ] [ $($arms:tt)* ] [ $($out:tt)* ] (default $k:expr => $f:ident = $d:expr) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@decode_body ($r) [ $($ctor)::+ ]
            [ $($inits)* let mut $f = None; ]
            [ $($arms)* $k => $f = Some(crate::codec::CborDecode::decode_cbor($r)?), ]
            [ $($out)* $f: match $f { Some(v) => v, None => $d }, ]
            $($rest)*
        )
    };
    (@decode_body ($r:ident) [ $($ctor:ident)::+ ] [ $($inits:tt)* ] [ $($arms:tt)* ] [ $($out:tt)* ] (default $k:expr => $f:ident = $d:expr, with $($c:ident)::+) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@decode_body ($r) [ $($ctor)::+ ]
            [ $($inits)* let mut $f = None; ]
            [ $($arms)* $k => $f = Some($($c)::+::decode($r)?), ]
            [ $($out)* $f: match $f { Some(v) => v, None => $d }, ]
            $($rest)*
        )
    };
    (@decode_body ($r:ident) [ $($ctor:ident)::+ ] [ $($inits:tt)* ] [ $($arms:tt)* ] [ $($out:tt)* ] (default $k:expr => $f:ident = $d:expr, dec $df:path) $($rest:tt)*) => {
        crate::codec::__cbor_map_ops!(@decode_body ($r) [ $($ctor)::+ ]
            [ $($inits)* let mut $f = None; ]
            [ $($arms)* $k => $f = Some($df($r)?), ]
            [ $($out)* $f: match $f { Some(v) => v, None => $d }, ]
            $($rest)*
        )
    };
}

/// Implements `CborEncode` and `CborDecode` for a struct that is encoded as a
/// CBOR map with integer keys.
///
/// The table has one entry per wire key:
///
/// - `(req KEY => field)`: a required field. Decoding fails with `Malformed` if
///   the key is missing.
/// - `(default KEY => field = EXPR)`: a field that decodes to `EXPR` if the key
///   is missing. Encoding always writes it.
/// - `(emit KEY => FN)`: a key with no struct field. Encoding writes the key
///   and then calls `FN(w)` to write the value, and decoding skips it. Use it
///   for CDDL fields that the Rust type does not model yet.
///
/// A `req` or `default` entry may end with `with MODULE`, which encodes and
/// decodes the field with `MODULE::encode` and `MODULE::decode`, or with
/// `dec FN`, which decodes it with `FN` and encodes it with `CborEncode`.
/// Otherwise the field uses its own `CborEncode` and `CborDecode` impls.
///
/// Encoding writes the entries in table order, so list them by ascending key.
/// Decoding accepts keys in any order, skips unknown keys, and keeps the last
/// value of a repeated key. See `cbor_messages!` for what the generated code
/// looks like.
macro_rules! cbor_struct_codec {
    ($name:ident { $($entry:tt),* $(,)? }) => {
        impl crate::codec::CborEncode for $name {
            fn encode_cbor(&self, w: &mut osp_cbor::CborWriter) {
                crate::codec::__cbor_map_ops!(@struct_encode_bind (self, w) [] [] $($entry)*);
            }
        }

        impl crate::codec::CborDecode for $name {
            fn decode_cbor(r: &mut osp_cbor::CborReader<'_>) -> Result<Self, osp_cbor::CborError> {
                crate::codec::__cbor_map_ops!(@decode_body (r) [Self] [] [] [] $($entry)*)
            }
        }
    };
}

/// Generates `pub(super) fn encode` and `pub(super) fn decode` for a group of
/// `OspMessage` variants. Each variant has a table that names its fields, in
/// the same syntax as `cbor_struct_codec!`.
///
/// For example, this invocation:
///
/// ```ignore
/// cbor_messages! {
///     AgentInfoRequest => {
///         (req 0 => request_id),
///     },
///     PresentationTerminationRequest => {
///         (req 0 => request_id),
///         (req 1 => presentation_id),
///         (default 2 => reason = 1),
///     },
/// }
/// ```
///
/// generates the equivalent of:
///
/// ```ignore
/// pub(super) fn encode(msg: &OspMessage, w: &mut CborWriter) -> Result<(), CborError> {
///     match msg {
///         OspMessage::AgentInfoRequest { request_id } => {
///             w.write_map_header(1);
///             w.write_uint(0);
///             request_id.encode_cbor(w);
///             Ok(())
///         }
///         OspMessage::PresentationTerminationRequest { request_id, presentation_id, reason } => {
///             w.write_map_header(3);
///             w.write_uint(0);
///             request_id.encode_cbor(w);
///             w.write_uint(1);
///             presentation_id.encode_cbor(w);
///             w.write_uint(2);
///             reason.encode_cbor(w);
///             Ok(())
///         }
///         _ => Err(CborError::Malformed),
///     }
/// }
///
/// pub(super) fn decode(
///     msg_type: MessageType,
///     r: &mut CborReader<'_>,
/// ) -> Result<OspMessage, CborError> {
///     match msg_type {
///         MessageType::AgentInfoRequest => {
///             let n = r.read_map_header()?;
///             let mut request_id = None;
///             for _ in 0..n {
///                 match r.read_uint()? {
///                     0 => request_id = Some(CborDecode::decode_cbor(r)?),
///                     _ => r.skip_value()?,
///                 }
///             }
///             Ok(OspMessage::AgentInfoRequest {
///                 request_id: request_id.ok_or(CborError::Malformed)?,
///             })
///         }
///         MessageType::PresentationTerminationRequest => {
///             let n = r.read_map_header()?;
///             let mut request_id = None;
///             let mut presentation_id = None;
///             let mut reason = None;
///             for _ in 0..n {
///                 match r.read_uint()? {
///                     0 => request_id = Some(CborDecode::decode_cbor(r)?),
///                     1 => presentation_id = Some(CborDecode::decode_cbor(r)?),
///                     2 => reason = Some(CborDecode::decode_cbor(r)?),
///                     _ => r.skip_value()?,
///                 }
///             }
///             Ok(OspMessage::PresentationTerminationRequest {
///                 request_id: request_id.ok_or(CborError::Malformed)?,
///                 presentation_id: presentation_id.ok_or(CborError::Malformed)?,
///                 reason: reason.unwrap_or(1),
///             })
///         }
///         _ => Err(CborError::Malformed),
///     }
/// }
/// ```
///
/// The `_` arms are unreachable in practice: `framing.rs` only calls each
/// group's functions for the message types that group lists.
macro_rules! cbor_messages {
    (
        $( $variant:ident => { $($entry:tt),* $(,)? } ),* $(,)?
    ) => {
        pub(super) fn encode(
            msg: &crate::framing::OspMessage,
            w: &mut osp_cbor::CborWriter,
        ) -> Result<(), osp_cbor::CborError> {
            match msg {
                $(
                    crate::codec::cbor_messages!(@enc_pat $variant [] $($entry)*) => {
                        crate::codec::__cbor_map_ops!(@encode_body (w) [] [] $($entry)*);
                        Ok(())
                    }
                )*
                _ => Err(osp_cbor::CborError::Malformed),
            }
        }

        pub(super) fn decode(
            msg_type: osp_varuint::MessageType,
            r: &mut osp_cbor::CborReader<'_>,
        ) -> Result<crate::framing::OspMessage, osp_cbor::CborError> {
            match msg_type {
                $(
                    osp_varuint::MessageType::$variant => {
                        crate::codec::__cbor_map_ops!(@decode_body (r) [crate::framing::OspMessage::$variant] [] [] [] $($entry)*)
                    }
                )*
                _ => Err(osp_cbor::CborError::Malformed),
            }
        }
    };
    // Collect field bindings inside a match arm pattern without `emit` entries.
    (@enc_pat $variant:ident [ $($fields:ident,)* ]) => {
        crate::framing::OspMessage::$variant { $($fields),* }
    };
    (@enc_pat $variant:ident [ $($fields:ident,)* ] (emit $k:expr => $ef:path) $($rest:tt)*) => {
        crate::codec::cbor_messages!(@enc_pat $variant [ $($fields,)* ] $($rest)*)
    };
    (@enc_pat $variant:ident [ $($fields:ident,)* ] ($tag:ident $k:expr => $f:ident $($tail:tt)*) $($rest:tt)*) => {
        crate::codec::cbor_messages!(@enc_pat $variant [ $($fields,)* $f, ] $($rest)*)
    };
}

pub(crate) use __cbor_map_ops;
pub(crate) use cbor_enum;
pub(crate) use cbor_messages;
pub(crate) use cbor_struct_codec;
