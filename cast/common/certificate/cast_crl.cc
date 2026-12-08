// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/certificate/cast_crl.h"

#include <time.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include "cast/common/certificate/date_time.h"
#include "cast/common/public/parsed_certificate.h"
#include "cast/common/public/trust_store.h"
#include "util/crypto/sha2.h"
#include "util/osp_logging.h"

namespace openscreen::cast {
namespace {

enum CrlVersion {
  // version 0: Spki Hash Algorithm = SHA-256
  //            Signature Algorithm = RSA-PKCS1 V1.5 with SHA-256
  kCrlVersion0 = 0,
};

// When verifying a fallback Cast CRL, ignore its embedded validity range and
// treat it as valid from `build_time` for 20 weeks.
constexpr std::chrono::seconds kFallbackCrlValidity = std::chrono::weeks{20};

bool TryDateTimeFromSeconds(uint64_t seconds, DateTime* out) {
  if (seconds > static_cast<uint64_t>(std::numeric_limits<time_t>::max())) {
    return false;
  }
  return DateTimeFromSeconds(seconds, out);
}

// Verifies the CRL is signed by a trusted CRL authority at
// `issuer_verification_time`, and verifies the signature of `tbs_crl` and its
// validity at `verification_time`. The validity period of the CRL is adjusted
// to be the earliest of the issuer certificate chain's expiration and the CRL's
// expiration (unless `is_fallback_crl` is true) and stored in
// `overall_not_after`.
bool VerifyCRL(const proto::Crl& crl,
               const proto::TbsCrl& tbs_crl,
               const DateTime& verification_time,
               const DateTime& issuer_verification_time,
               TrustStore* trust_store,
               bool is_fallback_crl,
               DateTime* overall_not_after) {
  if (crl.signer_cert().empty() || crl.signature().empty()) {
    OSP_DLOG_WARN << "CRL missing signer certificate or signature.";
    return false;
  }

  ErrorOr<TrustStore::CertificatePathResult> maybe_result_path =
      trust_store->FindCertificatePath({crl.signer_cert()},
                                       issuer_verification_time);
  if (!maybe_result_path) {
    OSP_DLOG_WARN << "CRL issuer certificate verification failed: "
                  << maybe_result_path.error();
    return false;
  }
  auto& result_path = maybe_result_path.value();
  ParsedCertificate* target_cert = result_path[0].get();

  if (!target_cert->VerifySignedData(DigestAlgorithm::kSha256,
                                     ByteViewFromString(crl.tbs_crl()),
                                     ByteViewFromString(crl.signature()))) {
    OSP_DLOG_WARN << "CRL signature verification failed.";
    return false;
  }

  // Verify the CRL is still valid.
  DateTime not_before;
  DateTime not_after;
  if (!TryDateTimeFromSeconds(tbs_crl.not_before_seconds(), &not_before) ||
      !TryDateTimeFromSeconds(tbs_crl.not_after_seconds(), &not_after)) {
    OSP_DLOG_WARN << "CRL validity timestamps are invalid or out of range.";
    return false;
  }
  if ((verification_time < not_before) || (not_after < verification_time)) {
    OSP_DLOG_WARN << "CRL is not time-valid.";
    return false;
  }

  // Set CRL expiry to the earliest of the cert chain expiry and CRL expiry
  // (excluding trust anchor). No intermediates are provided above, so this
  // just amounts to `signer_cert` vs. `not_after_seconds`. Fallback CRLs
  // ignore the issuer certificate's expiry window.
  *overall_not_after = not_after;
  if (!is_fallback_crl) {
    ErrorOr<DateTime> maybe_not_after = target_cert->GetNotAfterTime();
    if (!maybe_not_after) {
      OSP_DLOG_WARN << "Failed to read CRL signer certificate notAfter: "
                    << maybe_not_after.error();
      return false;
    }
    DateTime& cert_not_after = maybe_not_after.value();
    if (cert_not_after < *overall_not_after) {
      *overall_not_after = cert_not_after;
    }
  }

  // Perform sanity check on serial numbers.
  for (const auto& range : tbs_crl.revoked_serial_number_ranges()) {
    uint64_t first_serial_number = range.first_serial_number();
    uint64_t last_serial_number = range.last_serial_number();
    if (last_serial_number < first_serial_number) {
      OSP_DLOG_WARN << "CRL has malformed serial number range.";
      return false;
    }
  }

  return true;
}

std::unique_ptr<CastCRL> ParseAndVerifyCRLInternal(
    const std::string& crl_proto,
    const DateTime& verification_time,
    const DateTime& issuer_verification_time,
    TrustStore* trust_store,
    const std::optional<DateTime>& fallback_build_time) {
  OSP_CHECK(trust_store);

  const bool is_fallback_crl = fallback_build_time.has_value();
  std::optional<std::pair<uint64_t, uint64_t>> fallback_validity;
  if (fallback_build_time.has_value()) {
    const std::optional<std::chrono::sys_seconds> build_seconds =
        DateTimeToSysSeconds(*fallback_build_time);
    if (!build_seconds || build_seconds->time_since_epoch().count() < 0) {
      OSP_DLOG_WARN << "Fallback CRL build time is invalid or pre-epoch.";
      return nullptr;
    }
    const uint64_t not_before_seconds =
        static_cast<uint64_t>(build_seconds->time_since_epoch().count());
    constexpr uint64_t kFallbackCrlValiditySeconds =
        static_cast<uint64_t>(kFallbackCrlValidity.count());
    if (not_before_seconds >
        static_cast<uint64_t>(std::numeric_limits<time_t>::max()) -
            kFallbackCrlValiditySeconds) {
      OSP_DLOG_WARN << "Fallback CRL validity window overflows time_t.";
      return nullptr;
    }
    fallback_validity = std::make_pair(
        not_before_seconds, not_before_seconds + kFallbackCrlValiditySeconds);
  }

  proto::CrlBundle crl_bundle;
  if (!crl_bundle.ParseFromString(crl_proto)) {
    return nullptr;
  }
  for (const auto& crl : crl_bundle.crls()) {
    proto::TbsCrl tbs_crl;
    if (!tbs_crl.ParseFromString(crl.tbs_crl())) {
      OSP_LOG_WARN << "Binary TBS CRL could not be parsed.";
      continue;
    }
    if (tbs_crl.version() != kCrlVersion0) {
      OSP_LOG_WARN << "Binary TBS CRL has unknown version: "
                   << tbs_crl.version();
      continue;
    }
    if (fallback_validity.has_value()) {
      tbs_crl.set_not_before_seconds(fallback_validity->first);
      tbs_crl.set_not_after_seconds(fallback_validity->second);
    }
    DateTime overall_not_after;
    if (!VerifyCRL(crl, tbs_crl, verification_time, issuer_verification_time,
                   trust_store, is_fallback_crl, &overall_not_after)) {
      return nullptr;
    }
    // TODO(btolsch): Why is this 'return first successful CRL'?
    return std::make_unique<CastCRL>(tbs_crl, overall_not_after);
  }
  return nullptr;
}

}  // namespace

CastCRL::CastCRL(const proto::TbsCrl& tbs_crl,
                 const DateTime& overall_not_after) {
  // Parse the validity information.
  // Assume DateTimeFromSeconds will succeed. Successful call to VerifyCRL means
  // that these calls were successful.
  DateTimeFromSeconds(tbs_crl.not_before_seconds(), &not_before_);
  DateTimeFromSeconds(tbs_crl.not_after_seconds(), &not_after_);
  if (overall_not_after < not_after_) {
    not_after_ = overall_not_after;
  }

  // Parse the revoked hashes.
  for (const auto& hash : tbs_crl.revoked_public_key_hashes()) {
    revoked_hashes_.insert(hash);
  }

  // Parse the revoked serial ranges.
  for (const auto& range : tbs_crl.revoked_serial_number_ranges()) {
    std::string issuer_hash = range.issuer_public_key_hash();

    uint64_t first_serial_number = range.first_serial_number();
    uint64_t last_serial_number = range.last_serial_number();
    auto& serial_number_range = revoked_serial_numbers_[issuer_hash];
    serial_number_range.push_back({first_serial_number, last_serial_number});
  }
}

CastCRL::CastCRL(CastCRL&&) noexcept = default;
CastCRL& CastCRL::operator=(CastCRL&&) = default;
CastCRL::~CastCRL() = default;

// Verifies the revocation status of the certificate chain, at the specified
// time.
bool CastCRL::CheckRevocation(
    const std::vector<const ParsedCertificate*>& trusted_chain,
    const DateTime& time) const {
  if (trusted_chain.empty())
    return false;

  if ((time < not_before_) || (not_after_ < time)) {
    return false;
  }

  // Check revocation, starting from the trust anchor.
  for (size_t i = trusted_chain.size(); i > 0; --i) {
    size_t subject_index = i - 1;
    std::string spki_tlv = trusted_chain[subject_index]->GetSpkiTlv();
    if (spki_tlv.empty()) {
      return false;
    }

    ErrorOr<std::string> spki_hash = SHA256HashString(spki_tlv);
    if (spki_hash.is_error() ||
        (revoked_hashes_.find(spki_hash.value()) != revoked_hashes_.end())) {
      return false;
    }

    // Check if the subordinate certificate was revoked by serial number.
    if (subject_index > 0) {
      const auto issuer_iter = revoked_serial_numbers_.find(spki_hash.value());
      if (issuer_iter != revoked_serial_numbers_.end()) {
        const auto& subordinate = trusted_chain[subject_index - 1];
        uint64_t serial_number;

        // Only Google generated device certificates will be revoked by range.
        // These will always be less than 64 bits in length.
        ErrorOr<uint64_t> maybe_serial = subordinate->GetSerialNumber();
        if (!maybe_serial) {
          continue;
        }
        serial_number = maybe_serial.value();
        for (const auto& revoked_serial : issuer_iter->second) {
          if (revoked_serial.first_serial <= serial_number &&
              revoked_serial.last_serial >= serial_number) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

std::unique_ptr<CastCRL> ParseAndVerifyCRL(const std::string& crl_proto,
                                           const DateTime& time,
                                           TrustStore* trust_store) {
  return ParseAndVerifyCRLInternal(crl_proto, time, time, trust_store,
                                   std::nullopt);
}

std::unique_ptr<CastCRL> ParseAndVerifyFallbackCRL(
    const std::string& crl_proto,
    const DateTime& verification_time,
    const DateTime& build_time,
    const DateTime& issuer_verification_time,
    TrustStore* trust_store) {
  return ParseAndVerifyCRLInternal(crl_proto, verification_time,
                                   issuer_verification_time, trust_store,
                                   build_time);
}

}  // namespace openscreen::cast
