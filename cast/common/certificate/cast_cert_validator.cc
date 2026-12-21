// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/certificate/cast_cert_validator.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include "cast/common/certificate/cast_crl.h"
#include "cast/common/certificate/date_time.h"
#include "cast/common/public/parsed_certificate.h"
#include "cast/common/public/trust_store.h"
#include "platform/base/byte_span.h"
#include "util/osp_logging.h"

namespace openscreen::cast {
namespace {

// Returns the OID for the Audio-Only Cast policy
// (1.3.6.1.4.1.11129.2.5.2) in DER form.
static constexpr uint8_t kAudioOnlyPolicyBytes[] = {
    0x2B, 0x06, 0x01, 0x04, 0x01, 0xD6, 0x79, 0x02, 0x05, 0x02};
static constexpr ByteView kAudioOnlyPolicyOid{&kAudioOnlyPolicyBytes[0],
                                              sizeof(kAudioOnlyPolicyBytes)};

std::optional<DateTime> SysSecondsToDateTime(
    std::chrono::sys_seconds time_point) {
  const std::chrono::sys_days days =
      std::chrono::floor<std::chrono::days>(time_point);
  const std::chrono::year_month_day ymd{days};
  const int year = static_cast<int>(ymd.year());
  if (!ymd.ok() || year < 0 || year > kMaxValidYear) {
    return std::nullopt;
  }
  const std::chrono::hh_mm_ss<std::chrono::seconds> hms{time_point - days};
  DateTime result;
  result.year = static_cast<uint16_t>(year);
  result.month = static_cast<uint8_t>(static_cast<unsigned>(ymd.month()));
  result.day = static_cast<uint8_t>(static_cast<unsigned>(ymd.day()));
  result.hour = static_cast<uint8_t>(hms.hours().count());
  result.minute = static_cast<uint8_t>(hms.minutes().count());
  result.second = static_cast<uint8_t>(hms.seconds().count());
  return result;
}

// Computes an adjusted certificate validation date for expired long-term Cast
// device certificates within the 15-year grace period (see b/416790717).
// Returns std::nullopt if the chain does not qualify for the grace period.
std::optional<DateTime> GetLongTermGracePeriodDate(
    const std::vector<std::string>& der_certs,
    const DateTime& time) {
  if (der_certs.empty()) {
    return std::nullopt;
  }

  const std::optional<std::chrono::sys_seconds> verification_time =
      DateTimeToSysSeconds(time);
  if (!verification_time) {
    OSP_DLOG_WARN << "Invalid verification time while checking expiry grace "
                     "period.";
    return std::nullopt;
  }

  std::chrono::sys_seconds min_not_after = std::chrono::sys_seconds::max();
  std::chrono::seconds min_validity_duration = std::chrono::seconds::max();
  std::chrono::sys_seconds leaf_not_after;

  for (size_t i = 0; i < der_certs.size(); ++i) {
    ErrorOr<std::unique_ptr<ParsedCertificate>> parsed =
        ParsedCertificate::ParseFromDER(ByteViewFromString(der_certs[i]));
    if (!parsed) {
      OSP_DLOG_WARN << "Failed to parse cert " << i
                    << " while checking expiry grace period: "
                    << parsed.error();
      return std::nullopt;
    }
    ErrorOr<DateTime> maybe_not_before = parsed.value()->GetNotBeforeTime();
    ErrorOr<DateTime> maybe_not_after = parsed.value()->GetNotAfterTime();
    if (!maybe_not_before || !maybe_not_after) {
      OSP_DLOG_WARN << "Failed to read validity times on cert " << i << ": "
                    << (!maybe_not_before ? maybe_not_before.error()
                                          : maybe_not_after.error());
      return std::nullopt;
    }
    const std::optional<std::chrono::sys_seconds> not_before =
        DateTimeToSysSeconds(maybe_not_before.value());
    const std::optional<std::chrono::sys_seconds> not_after =
        DateTimeToSysSeconds(maybe_not_after.value());
    if (!not_before || !not_after) {
      OSP_DLOG_WARN << "Out-of-range validity date on cert " << i
                    << " while checking expiry grace period.";
      return std::nullopt;
    }

    if (i == 0) {
      leaf_not_after = *not_after;
    }
    min_not_after = std::min(min_not_after, *not_after);
    min_validity_duration =
        std::min(min_validity_duration, *not_after - *not_before);
  }

  // Long-term certificates have a validity duration greater than 5 years, and
  // receive a 15-year grace period beyond the leaf certificate's notAfter date.
  constexpr std::chrono::seconds kMinValidityDuration =
      std::chrono::days{5 * 365};
  constexpr std::chrono::seconds kMaxValidityDuration =
      std::chrono::days{15 * 365};
  constexpr std::chrono::seconds kGraceMargin = std::chrono::days{7};

  // Guard leaf_not_after + kMaxValidityDuration against signed int64_t
  // overflow on untrusted certificate timestamps.
  if (leaf_not_after.time_since_epoch().count() >
      std::numeric_limits<int64_t>::max() - kMaxValidityDuration.count()) {
    return std::nullopt;
  }
  const std::chrono::sys_seconds max_validity_date =
      leaf_not_after + kMaxValidityDuration;

  if (min_not_after <= *verification_time &&
      *verification_time <= max_validity_date &&
      min_validity_duration > kMinValidityDuration) {
    return SysSecondsToDateTime(min_not_after - kGraceMargin);
  }
  return std::nullopt;
}

CastDeviceCertPolicy GetAudioPolicy(
    const std::vector<const ParsedCertificate*>& path) {
  // Cast device certificates use the policy 1.3.6.1.4.1.11129.2.5.2 to indicate
  // it is *restricted* to an audio-only device whereas the absence of a policy
  // means it is unrestricted.
  //
  // This is somewhat different than RFC 5280's notion of policies, so policies
  // are checked separately outside of path building.
  //
  // See the unit-tests VerifyCastDeviceCertTest.Policies* for some
  // concrete examples of how this works.
  //
  // Iterate over all the certificates, including the root certificate. If any
  // certificate contains the audio-only policy, the whole chain is considered
  // constrained to audio-only device certificates.
  //
  // Policy mappings are not accounted for. The expectation is that top-level
  // intermediates issued with audio-only will have no mappings. If subsequent
  // certificates in the chain do, it won't matter as the chain is already
  // restricted to being audio-only.
  CastDeviceCertPolicy policy = CastDeviceCertPolicy::kUnrestricted;
  for (size_t i = 0; i < path.size(); ++i) {
    if (path[i]->HasPolicyOid(kAudioOnlyPolicyOid)) {
      policy = CastDeviceCertPolicy::kAudioOnly;
      break;
    }
  }
  return policy;
}

}  // namespace

Error VerifyDeviceCert(const std::vector<std::string>& der_certs,
                       const DateTime& time,
                       std::unique_ptr<ParsedCertificate>* target_cert,
                       CastDeviceCertPolicy* policy,
                       const CastCRL* crl,
                       CRLPolicy crl_policy,
                       TrustStore* trust_store) {
  return VerifyDeviceCert(der_certs, time, target_cert, policy, crl,
                          /*fallback_crl=*/nullptr, crl_policy, trust_store,
                          static_cast<CertVerificationDiagnostics*>(nullptr));
}

Error VerifyDeviceCert(const std::vector<std::string>& der_certs,
                       const DateTime& time,
                       std::unique_ptr<ParsedCertificate>* target_cert,
                       CastDeviceCertPolicy* policy,
                       const CastCRL* crl,
                       const CastCRL* fallback_crl,
                       CRLPolicy crl_policy,
                       TrustStore* trust_store,
                       bool* used_fallback_crl) {
  CertVerificationDiagnostics diagnostics;
  Error result =
      VerifyDeviceCert(der_certs, time, target_cert, policy, crl, fallback_crl,
                       crl_policy, trust_store, &diagnostics);
  if (used_fallback_crl) {
    *used_fallback_crl = diagnostics.used_fallback_crl;
  }
  return result;
}

Error VerifyDeviceCert(const std::vector<std::string>& der_certs,
                       const DateTime& time,
                       std::unique_ptr<ParsedCertificate>* target_cert,
                       CastDeviceCertPolicy* policy,
                       const CastCRL* crl,
                       const CastCRL* fallback_crl,
                       CRLPolicy crl_policy,
                       TrustStore* trust_store,
                       CertVerificationDiagnostics* diagnostics) {
  if (diagnostics) {
    *diagnostics = {};
  }

  // Fail early if CRL is required but not provided.
  if (!crl && crl_policy == CRLPolicy::kCrlRequired) {
    return Error::Code::kErrCrlInvalid;
  }

  ErrorOr<TrustStore::CertificatePathResult> maybe_result_path =
      trust_store->FindCertificatePath(der_certs, time);
  // Legacy Cast devices shipped with long-term (>5-year) device certificates
  // that cannot be rotated easily in the field (b/416790717). If path
  // validation failed only on expiry, retry at min_not_after - 7 days when
  // `time` is within the 15-year grace window. Revocation below is still
  // checked against the real `time`.
  // TODO(crbug.com/455642501): Parse `der_certs` once before
  // FindCertificatePath so this fallback does not re-parse the chain.
  if (!maybe_result_path &&
      maybe_result_path.error().code() == Error::Code::kErrCertsDateInvalid) {
    if (const std::optional<DateTime> grace_time =
            GetLongTermGracePeriodDate(der_certs, time)) {
      maybe_result_path =
          trust_store->FindCertificatePath(der_certs, *grace_time);
      if (maybe_result_path && diagnostics) {
        diagnostics->used_expiry_grace_period = true;
      }
    }
  }
  if (!maybe_result_path) {
    return maybe_result_path.error();
  }
  TrustStore::CertificatePathResult& result_path = maybe_result_path.value();
  if (result_path.empty() || result_path[0]->GetCommonName().empty()) {
    return Error::Code::kErrCertsRestrictions;
  }

  std::vector<const ParsedCertificate*> raw_path;
  raw_path.reserve(result_path.size());
  for (auto& cert : result_path) {
    raw_path.push_back(cert.get());
  }

  if (crl_policy == CRLPolicy::kCrlRequiredWithFallback) {
    if (fallback_crl) {
      if (!fallback_crl->CheckRevocation(raw_path, time)) {
        return Error::Code::kCertsRevokedByFallbackCrl;
      }
    } else if (!crl) {
      return Error::Code::kFallbackCrlInvalid;
    }

    if (!crl && diagnostics) {
      diagnostics->used_fallback_crl = true;
    }
  }

  if (crl && !crl->CheckRevocation(raw_path, time)) {
    return Error::Code::kErrCertsRevoked;
  }

  *policy = GetAudioPolicy(raw_path);
  *target_cert = std::move(result_path[0]);

  return Error::Code::kNone;
}

}  // namespace openscreen::cast
