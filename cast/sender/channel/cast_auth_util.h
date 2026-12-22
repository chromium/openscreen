// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_SENDER_CHANNEL_CAST_AUTH_UTIL_H_
#define CAST_SENDER_CHANNEL_CAST_AUTH_UTIL_H_

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "cast/common/certificate/cast_cert_validator.h"
#include "platform/base/byte_span.h"
#include "platform/base/error.h"

namespace openscreen::cast {
namespace proto {
class AuthResponse;
class CastMessage;
}  // namespace proto

enum class CRLPolicy;
struct DateTime;
class TrustStore;
class ParsedCertificate;

// Non-fatal diagnostic flags collected during Cast device authentication so
// embedders can record telemetry (e.g., Chrome's CastChannelFlag UMA) without
// coupling Open Screen to a metrics backend.
enum class CastAuthFlag : uint16_t {
  kNone = 0,
  kSha1DigestAlgorithm = 1 << 0,
  kSenderNonceMissing = 1 << 1,
  kSenderNonceMismatch = 1 << 2,
  kCrlMissing = 1 << 3,
  kCrlInvalid = 1 << 4,
  kCertificateRevoked = 1 << 5,
  kInvalidFallbackCrl = 1 << 6,
  kCertificateRevokedByFallbackCrl = 1 << 7,
  kCertificateAcceptedByFallbackCrl = 1 << 8,
  kExpiryGracePeriodUsed = 1 << 9,
};

using CastAuthFlags = uint16_t;

inline constexpr CastAuthFlags kCastAuthFlagsNone =
    static_cast<CastAuthFlags>(CastAuthFlag::kNone);

constexpr bool HasCastAuthFlag(CastAuthFlags flags, CastAuthFlag flag) {
  return (flags & static_cast<CastAuthFlags>(flag)) != 0;
}

class AuthContext {
 public:
  ~AuthContext();

  // Get an auth challenge context.
  // The same context must be used in the challenge and reply.
  static AuthContext Create();

  // Create a context with some seed nonce data for testing.
  static AuthContext CreateForTest(const std::string& nonce_data);

  // Verifies the nonce received in the response is equivalent to the one sent.
  // Returns success if `nonce_response` matches nonce_ (or if
  // `enforce_nonce_checking` is false). When `auth_flags` is non-null, sets
  // kSenderNonceMissing or kSenderNonceMismatch on mismatch.
  Error VerifySenderNonce(const std::string& nonce_response,
                          bool enforce_nonce_checking = false,
                          CastAuthFlags* auth_flags = nullptr) const;

  // The nonce challenge.
  const std::string& nonce() const { return nonce_; }

 private:
  explicit AuthContext(const std::string& nonce);

  const std::string nonce_;
};

// Authenticates the given `challenge_reply`:
// 1. Signature contained in the reply is valid.
// 2. certificate used to sign is rooted to a trusted CA.
ErrorOr<CastDeviceCertPolicy> AuthenticateChallengeReply(
    const proto::CastMessage& challenge_reply,
    const ParsedCertificate& peer_cert,
    const AuthContext& auth_context,
    TrustStore* cast_trust_store,
    TrustStore* crl_trust_store,
    CastAuthFlags* auth_flags = nullptr,
    CRLPolicy crl_policy = CRLPolicy::kCrlOptional);

// Exposed for testing only.
//
// Overloaded version of AuthenticateChallengeReply that allows modifying the
// crl policy and verification times.
ErrorOr<CastDeviceCertPolicy> AuthenticateChallengeReplyForTest(
    const proto::CastMessage& challenge_reply,
    const ParsedCertificate& peer_cert,
    const AuthContext& auth_context,
    CRLPolicy crl_policy,
    TrustStore* cast_trust_store,
    TrustStore* crl_trust_store,
    const DateTime& verification_time,
    CastAuthFlags* auth_flags = nullptr);

// Performs a quick check of the TLS certificate for time validity requirements.
Error VerifyTLSCertificateValidity(const ParsedCertificate& peer_cert,
                                   std::chrono::seconds verification_time);

// Auth-library specific implementation of cryptographic signature verification
// routines. Verifies that `response` contains a valid signature of
// `signature_input`.
ErrorOr<CastDeviceCertPolicy> VerifyCredentials(
    const proto::AuthResponse& response,
    ByteView signature_input,
    TrustStore* cast_trust_store,
    TrustStore* crl_trust_store,
    bool enforce_revocation_checking = false,
    bool enforce_sha256_checking = false,
    CastAuthFlags* auth_flags = nullptr);

// Exposed for testing only.
//
// Overloaded version of VerifyCredentials that allows modifying the crl policy
// and verification times.
ErrorOr<CastDeviceCertPolicy> VerifyCredentialsForTest(
    const proto::AuthResponse& response,
    ByteView signature_input,
    CRLPolicy crl_policy,
    TrustStore* cast_trust_store,
    TrustStore* crl_trust_store,
    const DateTime& verification_time,
    bool enforce_sha256_checking = false,
    CastAuthFlags* auth_flags = nullptr);

}  // namespace openscreen::cast

#endif  // CAST_SENDER_CHANNEL_CAST_AUTH_UTIL_H_
