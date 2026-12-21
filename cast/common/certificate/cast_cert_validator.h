// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_COMMON_CERTIFICATE_CAST_CERT_VALIDATOR_H_
#define CAST_COMMON_CERTIFICATE_CAST_CERT_VALIDATOR_H_

#include <memory>
#include <string>
#include <vector>

#include "cast/common/public/certificate_types.h"
#include "platform/base/error.h"

namespace openscreen::cast {

class CastCRL;
class ParsedCertificate;
class TrustStore;

// Describes the policy for a Device certificate.
enum class CastDeviceCertPolicy {
  // The device certificate is unrestricted.
  kUnrestricted,

  // The device certificate is for an audio-only device.
  kAudioOnly,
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

// Verifies a cast device certificate given a chain of DER-encoded certificates.
//
// Inputs:
//
// * `der_certs` is a chain of DER-encoded certificates:
//   * `der_certs[0]` is the target certificate (i.e. the device certificate).
//   * `der_certs[1..n-1]` are intermediates certificates to use in path
//     building.  Their ordering does not matter.
//
// * `time` is the timestamp to use for determining if the certificate is
//   expired.
//
// * `crl` is the CRL to check for certificate revocation status.
//   If this is a nullptr, then revocation checking is currently disabled.
//
// * `crl_policy` is for choosing how to handle the absence of a CRL.
//   If CRL_REQUIRED is passed, then an empty `crl` input would result
//   in a failed verification. Otherwise, `crl` is ignored if it is absent.
//
// * `trust_store` is a set of trusted certificates that may act as root CAs
//   during chain verification.
//
// Outputs:
//
// Returns Error::Code::kNone on success.  Otherwise, the corresponding
// Error::Code.  On success, the output parameters are filled with more details:
//
//   * `target_cert` is filled with a ParsedCertificate corresponding to the
//     device's certificate and can be used to verify signatures using the
//     device certificate's public key, as well as to extract other properties
//     from the device certificate (Common Name).
//   * `policy` is filled with an indication of the device certificate's policy
//     (i.e. is it for audio-only devices or is it unrestricted?)
[[nodiscard]] Error VerifyDeviceCert(
    const std::vector<std::string>& der_certs,
    const DateTime& time,
    std::unique_ptr<ParsedCertificate>* target_cert,
    CastDeviceCertPolicy* policy,
    const CastCRL* crl,
    CRLPolicy crl_policy,
    TrustStore* trust_store);

// Non-fatal diagnostic flags collected during certificate verification so
// embedders can record telemetry without coupling Open Screen to a metrics
// backend.
struct CertVerificationDiagnostics {
  // Set if an expired long-term (>5-year) device certificate succeeded using
  // the 15-year expiry grace period (b/416790717).
  bool used_expiry_grace_period = false;

  // Set if verification succeeded via the fallback CRL because no valid device
  // CRL was provided.
  bool used_fallback_crl = false;
};

// Overload supporting a fallback CRL under
// `CRLPolicy::kCrlRequiredWithFallback`. When non-null, `*used_fallback_crl` is
// initialized to false and set to true if verification succeeds solely via
// `fallback_crl` (no device `crl` was provided).
[[nodiscard]] Error VerifyDeviceCert(
    const std::vector<std::string>& der_certs,
    const DateTime& time,
    std::unique_ptr<ParsedCertificate>* target_cert,
    CastDeviceCertPolicy* policy,
    const CastCRL* crl,
    const CastCRL* fallback_crl,
    CRLPolicy crl_policy,
    TrustStore* trust_store,
    bool* used_fallback_crl = nullptr);

// Overload that also populates structured non-fatal verification diagnostics.
[[nodiscard]] Error VerifyDeviceCert(
    const std::vector<std::string>& der_certs,
    const DateTime& time,
    std::unique_ptr<ParsedCertificate>* target_cert,
    CastDeviceCertPolicy* policy,
    const CastCRL* crl,
    const CastCRL* fallback_crl,
    CRLPolicy crl_policy,
    TrustStore* trust_store,
    CertVerificationDiagnostics* diagnostics);

}  // namespace openscreen::cast

#endif  // CAST_COMMON_CERTIFICATE_CAST_CERT_VALIDATOR_H_
