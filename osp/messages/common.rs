// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Types and CBOR helpers shared by several message areas.

use crate::codec::{cbor_array_codec, cbor_enum, cbor_struct_codec};

cbor_enum! {
    pub enum OspResult {
        Success = 1,
        InvalidUrl = 10,
        InvalidPresentationId = 11,
        Timeout = 100,
        TransientError = 101,
        PermanentError = 102,
        Terminating = 103,
        UnknownError = 199,
    } fallback UnknownError
}

#[derive(Debug, Copy, Clone, Default, PartialEq)]
pub struct MediaTimelineRange {
    pub start: f64,
    pub end: f64,
}

cbor_array_codec!(MediaTimelineRange[start, end]);

#[derive(Debug, Copy, Clone, Default, PartialEq, Eq)]
pub struct VideoResolution {
    pub height: u64,
    pub width: u64,
}

cbor_struct_codec!(VideoResolution {
    (default 0 => height = 0),
    (default 1 => width = 0),
});

#[derive(Debug, Copy, Clone, Default, PartialEq, Eq)]
pub struct Ratio {
    pub antecedent: u64,
    pub consequent: u64,
}

cbor_array_codec!(Ratio[antecedent, consequent]);
