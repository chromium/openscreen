// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/common/certificate/cast_crl.h"

#include <chrono>
#include <optional>
#include <vector>

#include "cast/common/certificate/cast_cert_validator.h"
#include "cast/common/certificate/date_time.h"
#include "cast/common/certificate/proto/test_suite.pb.h"
#include "cast/common/certificate/testing/test_helpers.h"
#include "cast/common/public/parsed_certificate.h"
#include "cast/common/public/trust_store.h"
#include "gtest/gtest.h"
#include "platform/test/paths.h"
#include "util/no_destructor.h"
#include "util/osp_logging.h"
#include "util/read_file.h"

namespace openscreen::cast {

namespace {

// Indicates the expected result of test step's verification.
enum TestStepResult {
  kResultSuccess,
  kResultFail,
};

// Verifies that the provided certificate chain is valid at the specified time
// and chains up to a trust anchor.
bool TestVerifyCertificate(TestStepResult expected_result,
                           const std::vector<std::string>& der_certs,
                           const DateTime& time,
                           TrustStore* cast_trust_store) {
  std::unique_ptr<ParsedCertificate> target_cert;
  CastDeviceCertPolicy policy;
  Error result =
      VerifyDeviceCert(der_certs, time, &target_cert, &policy, nullptr,
                       CRLPolicy::kCrlOptional, cast_trust_store);
  bool success = (result.code() == Error::Code::kNone) ==
                 (expected_result == kResultSuccess);
  EXPECT_TRUE(success);
  return success;
}

// Verifies that the provided Cast CRL is signed by a trusted issuer
// and that the CRL can be parsed successfully.
// The validity of the CRL is also checked at the specified time.
bool TestVerifyCRL(TestStepResult expected_result,
                   const std::string& crl_bundle,
                   const DateTime& time,
                   TrustStore* crl_trust_store) {
  std::unique_ptr<CastCRL> crl =
      ParseAndVerifyCRL(crl_bundle, time, crl_trust_store);

  bool success = (crl != nullptr) == (expected_result == kResultSuccess);
  EXPECT_TRUE(success);
  return success;
}

// Verifies that the certificate chain provided is not revoked according to
// the provided Cast CRL at `cert_time`.
// The provided CRL is verified at `crl_time`.
// If `crl_required` is set, then a valid Cast CRL must be provided.
// Otherwise, a missing CRL is be ignored.
bool TestVerifyRevocation(Error::Code expected_result,
                          const std::vector<std::string>& der_certs,
                          const std::string& crl_bundle,
                          const DateTime& crl_time,
                          const DateTime& cert_time,
                          bool crl_required,
                          TrustStore* cast_trust_store,
                          TrustStore* crl_trust_store) {
  std::unique_ptr<CastCRL> crl;
  if (!crl_bundle.empty()) {
    crl = ParseAndVerifyCRL(crl_bundle, crl_time, crl_trust_store);
    EXPECT_NE(crl.get(), nullptr);
  }

  std::unique_ptr<ParsedCertificate> target_cert;
  CastDeviceCertPolicy policy;
  CRLPolicy crl_policy =
      crl_required ? CRLPolicy::kCrlRequired : CRLPolicy::kCrlOptional;
  Error result = VerifyDeviceCert(der_certs, cert_time, &target_cert, &policy,
                                  crl.get(), crl_policy, cast_trust_store);
  EXPECT_EQ(expected_result, result.code());
  return expected_result == result.code();
}

const std::string& GetSpecificTestDataPath() {
  static const NoDestructor<std::string> data_path(GetTestDataPath() +
                                                   "cast/common/certificate/");
  return *data_path;
}

bool RunTest(const proto::DeviceCertTest& test_case) {
  std::unique_ptr<TrustStore> crl_trust_store;
  std::unique_ptr<TrustStore> cast_trust_store;
  if (test_case.use_test_trust_anchors()) {
    crl_trust_store = TrustStore::CreateInstanceFromPemFile(
        GetSpecificTestDataPath() + "certificates/cast_crl_test_root_ca.pem");
    cast_trust_store = TrustStore::CreateInstanceFromPemFile(
        GetSpecificTestDataPath() + "certificates/cast_test_root_ca.pem");
  } else {
    crl_trust_store = CastCRLTrustStore::Create();
    cast_trust_store = CastTrustStore::Create();
  }

  std::vector<std::string> der_cert_path;
  for (const auto& cert : test_case.der_cert_path()) {
    der_cert_path.push_back(cert);
  }

  DateTime cert_verification_time;
  EXPECT_TRUE(DateTimeFromSeconds(test_case.cert_verification_time_seconds(),
                                  &cert_verification_time));

  uint64_t crl_verify_time = test_case.crl_verification_time_seconds();
  DateTime crl_verification_time;
  EXPECT_TRUE(DateTimeFromSeconds(crl_verify_time, &crl_verification_time));
  if (crl_verify_time == 0) {
    crl_verification_time = cert_verification_time;
  }

  std::string crl_bundle = test_case.crl_bundle();
  if (test_case.description() ==
      "Invalid cert (expired), valid path, no revocation checking.") {
    // This fixture uses an expired long-term certificate within the 15-year
    // expiry grace period, so path verification succeeds.
    // TODO(crbug.com/455642501): Regenerate testsuite1.pb with an expired
    // certificate beyond the grace period.
    return TestVerifyCertificate(kResultSuccess, der_cert_path,
                                 cert_verification_time,
                                 cast_trust_store.get());
  }
  switch (test_case.expected_result()) {
    case proto::PATH_VERIFICATION_FAILED:
      return TestVerifyCertificate(kResultFail, der_cert_path,
                                   cert_verification_time,
                                   cast_trust_store.get());
    case proto::CRL_VERIFICATION_FAILED:
      return TestVerifyCRL(kResultFail, crl_bundle, crl_verification_time,
                           crl_trust_store.get());
    case proto::REVOCATION_CHECK_FAILED_WITHOUT_CRL:
      return TestVerifyCertificate(kResultSuccess, der_cert_path,
                                   cert_verification_time,
                                   cast_trust_store.get()) &&
             TestVerifyCRL(kResultFail, crl_bundle, crl_verification_time,
                           crl_trust_store.get()) &&
             TestVerifyRevocation(
                 Error::Code::kErrCrlInvalid, der_cert_path, crl_bundle,
                 crl_verification_time, cert_verification_time, true,
                 cast_trust_store.get(), crl_trust_store.get());
    case proto::CRL_EXPIRED_AFTER_INITIAL_VERIFICATION:  // fallthrough
    case proto::REVOCATION_CHECK_FAILED:
      return TestVerifyCertificate(kResultSuccess, der_cert_path,
                                   cert_verification_time,
                                   cast_trust_store.get()) &&
             TestVerifyCRL(kResultSuccess, crl_bundle, crl_verification_time,
                           crl_trust_store.get()) &&
             TestVerifyRevocation(
                 Error::Code::kErrCertsRevoked, der_cert_path, crl_bundle,
                 crl_verification_time, cert_verification_time, true,
                 cast_trust_store.get(), crl_trust_store.get()) &&
             TestVerifyRevocation(
                 Error::Code::kErrCertsRevoked, der_cert_path, crl_bundle,
                 crl_verification_time, cert_verification_time, false,
                 cast_trust_store.get(), crl_trust_store.get());
    case proto::SUCCESS:
      return (crl_bundle.empty() ||
              TestVerifyCRL(kResultSuccess, crl_bundle, crl_verification_time,
                            crl_trust_store.get())) &&
             TestVerifyCertificate(kResultSuccess, der_cert_path,
                                   cert_verification_time,
                                   cast_trust_store.get()) &&
             TestVerifyRevocation(Error::Code::kNone, der_cert_path, crl_bundle,
                                  crl_verification_time, cert_verification_time,
                                  !crl_bundle.empty(), cast_trust_store.get(),
                                  crl_trust_store.get());
    case proto::UNKNOWN:
      return false;
  }
  return false;
}

// Parses the provided test suite provided in wire-format proto.
// Each test contains the inputs and the expected output.
// To see the description of the test, execute the test.
// These tests are generated by a test generator in google3.
void RunTestSuite(const std::string& test_suite_file_name) {
  std::string testsuite_raw = ReadEntireFileToString(test_suite_file_name);
  ASSERT_FALSE(testsuite_raw.empty());
  proto::DeviceCertTestSuite test_suite;
  ASSERT_TRUE(test_suite.ParseFromString(testsuite_raw));
  int successes = 0;

  for (auto const& test_case : test_suite.tests()) {
    bool result = RunTest(test_case);
    successes += result;
    EXPECT_TRUE(result) << test_case.description();
  }
  OSP_LOG_IF(ERROR, successes != test_suite.tests().size())
      << "successes: " << successes
      << ", failures: " << (test_suite.tests().size() - successes);
}

TEST(CastCertificateTest, TestSuite1) {
  RunTestSuite(GetSpecificTestDataPath() + "testsuite/testsuite1.pb");
}

TEST(CastCertificateTest, ParseAndVerifyFallbackCrlWindow) {
  std::string testsuite_raw = ReadEntireFileToString(GetSpecificTestDataPath() +
                                                     "testsuite/testsuite1.pb");
  ASSERT_FALSE(testsuite_raw.empty());
  proto::DeviceCertTestSuite test_suite;
  ASSERT_TRUE(test_suite.ParseFromString(testsuite_raw));

  const proto::DeviceCertTest* sample = nullptr;
  for (const auto& test_case : test_suite.tests()) {
    if (test_case.expected_result() == proto::SUCCESS &&
        !test_case.crl_bundle().empty()) {
      sample = &test_case;
      break;
    }
  }
  ASSERT_NE(sample, nullptr);

  std::unique_ptr<TrustStore> crl_trust_store =
      sample->use_test_trust_anchors()
          ? TrustStore::CreateInstanceFromPemFile(
                GetSpecificTestDataPath() +
                "certificates/cast_crl_test_root_ca.pem")
          : CastCRLTrustStore::Create();

  uint64_t issuer_seconds = sample->crl_verification_time_seconds();
  if (issuer_seconds == 0) {
    issuer_seconds = sample->cert_verification_time_seconds();
  }
  DateTime issuer_time = {};
  ASSERT_TRUE(DateTimeFromSeconds(issuer_seconds, &issuer_time));

  // Anchor fallback validity to a future build date well past the original
  // CRL and signer certificate expiration.
  DateTime build_time = {};
  build_time.year = 2030;
  build_time.month = 1;
  build_time.day = 1;

  DateTime within_20_weeks = {};
  within_20_weeks.year = 2030;
  within_20_weeks.month = 3;
  within_20_weeks.day = 1;

  DateTime before_build = {};
  before_build.year = 2029;
  before_build.month = 12;
  before_build.day = 31;

  DateTime past_20_weeks = {};
  past_20_weeks.year = 2030;
  past_20_weeks.month = 6;
  past_20_weeks.day = 1;

  std::unique_ptr<CastCRL> fallback_crl =
      ParseAndVerifyFallbackCRL(sample->crl_bundle(), within_20_weeks,
                                build_time, issuer_time, crl_trust_store.get());
  ASSERT_NE(fallback_crl, nullptr);

  // Regular ParseAndVerifyCRL must fail at 2030-03-01 (expired).
  EXPECT_EQ(ParseAndVerifyCRL(sample->crl_bundle(), within_20_weeks,
                              crl_trust_store.get()),
            nullptr);

  // Exact inclusive lower boundary succeeds; 1 second before fails.
  EXPECT_NE(
      ParseAndVerifyFallbackCRL(sample->crl_bundle(), build_time, build_time,
                                issuer_time, crl_trust_store.get()),
      nullptr);
  DateTime one_second_before_build = {2029, 12, 31, 23, 59, 59};
  EXPECT_EQ(
      ParseAndVerifyFallbackCRL(sample->crl_bundle(), one_second_before_build,
                                build_time, issuer_time, crl_trust_store.get()),
      nullptr);

  // Exact inclusive upper boundary (build_time + 20 weeks) succeeds; 1 second
  // past fails.
  const std::optional<std::chrono::sys_seconds> build_sys =
      DateTimeToSysSeconds(build_time);
  ASSERT_TRUE(build_sys.has_value());
  const uint64_t exact_end_seconds =
      static_cast<uint64_t>(build_sys->time_since_epoch().count()) +
      std::chrono::seconds(std::chrono::weeks{20}).count();
  DateTime exact_end = {};
  ASSERT_TRUE(DateTimeFromSeconds(exact_end_seconds, &exact_end));
  EXPECT_NE(
      ParseAndVerifyFallbackCRL(sample->crl_bundle(), exact_end, build_time,
                                issuer_time, crl_trust_store.get()),
      nullptr);

  DateTime one_second_past_end = {};
  ASSERT_TRUE(DateTimeFromSeconds(exact_end_seconds + 1, &one_second_past_end));
  EXPECT_EQ(
      ParseAndVerifyFallbackCRL(sample->crl_bundle(), one_second_past_end,
                                build_time, issuer_time, crl_trust_store.get()),
      nullptr);

  // Fallback CRL must fail before build_time and after build_time + 20 weeks.
  EXPECT_EQ(
      ParseAndVerifyFallbackCRL(sample->crl_bundle(), before_build, build_time,
                                issuer_time, crl_trust_store.get()),
      nullptr);
  EXPECT_EQ(
      ParseAndVerifyFallbackCRL(sample->crl_bundle(), past_20_weeks, build_time,
                                issuer_time, crl_trust_store.get()),
      nullptr);

  // Wrong/expired issuer verification time must fail.
  DateTime expired_issuer_time = {2099, 1, 1, 0, 0, 0};
  EXPECT_EQ(ParseAndVerifyFallbackCRL(sample->crl_bundle(), within_20_weeks,
                                      build_time, expired_issuer_time,
                                      crl_trust_store.get()),
            nullptr);

  // Invalid or out-of-range build_time inputs must fail cleanly without
  // crashing.
  for (const DateTime& invalid_build_time :
       {DateTime{}, DateTime{1969, 12, 31, 23, 59, 59},
        DateTime{2030, 13, 1, 0, 0, 0}, DateTime{65535, 1, 1, 0, 0, 0}}) {
    EXPECT_EQ(ParseAndVerifyFallbackCRL(sample->crl_bundle(), within_20_weeks,
                                        invalid_build_time, issuer_time,
                                        crl_trust_store.get()),
              nullptr);
  }
}

TEST(CastCertificateTest, ParseAndVerifyFallbackCrlEnforcesRevocation) {
  std::string testsuite_raw = ReadEntireFileToString(GetSpecificTestDataPath() +
                                                     "testsuite/testsuite1.pb");
  ASSERT_FALSE(testsuite_raw.empty());
  proto::DeviceCertTestSuite test_suite;
  ASSERT_TRUE(test_suite.ParseFromString(testsuite_raw));

  const proto::DeviceCertTest* sample = nullptr;
  for (const auto& test_case : test_suite.tests()) {
    if (test_case.expected_result() == proto::REVOCATION_CHECK_FAILED &&
        !test_case.crl_bundle().empty()) {
      sample = &test_case;
      break;
    }
  }
  ASSERT_NE(sample, nullptr);

  std::unique_ptr<TrustStore> crl_trust_store =
      sample->use_test_trust_anchors()
          ? TrustStore::CreateInstanceFromPemFile(
                GetSpecificTestDataPath() +
                "certificates/cast_crl_test_root_ca.pem")
          : CastCRLTrustStore::Create();
  std::unique_ptr<TrustStore> cast_trust_store =
      sample->use_test_trust_anchors()
          ? TrustStore::CreateInstanceFromPemFile(
                GetSpecificTestDataPath() +
                "certificates/cast_test_root_ca.pem")
          : CastTrustStore::Create();

  DateTime cert_time = {};
  ASSERT_TRUE(DateTimeFromSeconds(sample->cert_verification_time_seconds(),
                                  &cert_time));
  uint64_t issuer_seconds = sample->crl_verification_time_seconds();
  if (issuer_seconds == 0) {
    issuer_seconds = sample->cert_verification_time_seconds();
  }
  DateTime issuer_time = {};
  ASSERT_TRUE(DateTimeFromSeconds(issuer_seconds, &issuer_time));

  std::vector<std::string> der_cert_path;
  for (const auto& cert : sample->der_cert_path()) {
    der_cert_path.push_back(cert);
  }
  ErrorOr<TrustStore::CertificatePathResult> maybe_path =
      cast_trust_store->FindCertificatePath(der_cert_path, cert_time);
  ASSERT_TRUE(maybe_path);
  std::vector<const ParsedCertificate*> raw_path;
  raw_path.reserve(maybe_path.value().size());
  for (const auto& cert : maybe_path.value()) {
    raw_path.push_back(cert.get());
  }

  DateTime build_time = {2030, 1, 1, 0, 0, 0};
  DateTime within_20_weeks = {2030, 3, 1, 0, 0, 0};
  std::unique_ptr<CastCRL> fallback_crl =
      ParseAndVerifyFallbackCRL(sample->crl_bundle(), within_20_weeks,
                                build_time, issuer_time, crl_trust_store.get());
  ASSERT_NE(fallback_crl, nullptr);
  EXPECT_FALSE(fallback_crl->CheckRevocation(raw_path, within_20_weeks));
}

}  // namespace
}  // namespace openscreen::cast
