// Copyright 2022 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_COMMON_CERTIFICATE_DATE_TIME_H_
#define CAST_COMMON_CERTIFICATE_DATE_TIME_H_

#include <stdint.h>

#include <chrono>
#include <optional>

#include "cast/common/public/certificate_types.h"

namespace openscreen::cast {

// RFC 5280 GeneralizedTime years are four decimal digits (0000..9999), which
// also fits safely inside std::chrono::year and DateTime::year (uint16_t).
inline constexpr uint16_t kMaxValidYear = 9999;

bool operator<(const DateTime& a, const DateTime& b);
bool operator>(const DateTime& a, const DateTime& b);
bool DateTimeFromSeconds(uint64_t seconds, DateTime* time);

// Validates `date_time` (year in [0, 9999], valid calendar date, hour <= 23,
// minute <= 59, second <= 60 with RFC 5280 leap second 60 clamped to 59) and
// converts it to UTC sys_seconds. Returns std::nullopt if any field is out of
// range.
std::optional<std::chrono::sys_seconds> DateTimeToSysSeconds(
    const DateTime& date_time);

// `time` is assumed to be valid.
std::chrono::seconds DateTimeToSeconds(const DateTime& time);

}  // namespace openscreen::cast

#endif  // CAST_COMMON_CERTIFICATE_DATE_TIME_H_
