// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Types and CBOR helpers shared by several message areas.

use crate::codec::cbor_enum;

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
