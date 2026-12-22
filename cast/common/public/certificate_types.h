// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_COMMON_PUBLIC_CERTIFICATE_TYPES_H_
#define CAST_COMMON_PUBLIC_CERTIFICATE_TYPES_H_

#include <stdint.h>

namespace openscreen::cast {

// This must be a UTC time.
struct DateTime {
  uint16_t year;
  uint8_t month;
  uint8_t day;
  uint8_t hour;
  uint8_t minute;
  uint8_t second;
};

enum class CRLPolicy {
  // Revocation is only checked if a CRL is provided.
  kCrlOptional,

  // Revocation is always checked. A missing CRL results in failure.
  kCrlRequired,

  // Revocation is always checked. Any provided `fallback_crl` is checked
  // alongside a device `crl` so a stale device CRL cannot shadow a revoking
  // fallback CRL. If no device CRL is provided, revocation is checked via
  // `fallback_crl`; missing both returns Error::Code::kFallbackCrlInvalid.
  kCrlRequiredWithFallback,
};

}  // namespace openscreen::cast

#endif  // CAST_COMMON_PUBLIC_CERTIFICATE_TYPES_H_
