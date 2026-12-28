// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/receiver/channel/static_credentials.h"

#include <openssl/pem.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"
#include "platform/base/byte_span.h"
#include "platform/test/paths.h"
#include "util/crypto/certificate_utils.h"
#include "util/crypto/pem_helpers.h"
#include "util/crypto/random_bytes.h"
#include "util/osp_logging.h"
#include "util/string_util.h"

namespace openscreen::cast {
namespace {

using FileUniquePtr = std::unique_ptr<FILE, decltype(&fclose)>;

constexpr char kDeviceCertificateId[] = "Test Device";

// A certificate block that is cut off in the middle of its contents.
constexpr char kTruncatedPemCertificate[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDmjCCAoKgAwIBAgIBKjANBgkqhkiG9w0BAQsFADBhMQswCQYDVQQGEwJVUzET\n"
    "-----END CERTIFICATE-----\n";

std::string GetTestDataFile(std::string_view filename) {
  return GetTestDataPath() + "cast/receiver/channel/" + std::string(filename);
}

std::vector<uint8_t> ToBytes(std::string_view der) {
  return std::vector<uint8_t>(der.begin(), der.end());
}

// The certificates in device_chain.pem, DER-encoded, in
// [leaf, intermediate, root] order.
std::vector<std::string> ReadDeviceChain() {
  return ReadCertificatesFromPemFile(GetTestDataFile("device_chain.pem"));
}

// A file in the test temporary directory that is deleted on destruction. The
// tests write their own PEM files to it, because GenerateCredentials() reads
// its inputs from file paths.
class ScopedTempFile {
 public:
  explicit ScopedTempFile(std::string_view name)
      : path_(::testing::TempDir() + "static_credentials_unittest_" +
              HexEncode(GenerateRandomBytes16()) + "_" + std::string(name)) {}
  ~ScopedTempFile() { std::remove(path_.c_str()); }

  ScopedTempFile(const ScopedTempFile&) = delete;
  ScopedTempFile& operator=(const ScopedTempFile&) = delete;

  const std::string& path() const { return path_; }

 private:
  const std::string path_;
};

// Writes `der_certs` to `file` as PEM certificates, in the given order,
// followed by `trailer`.
void WritePemCertificates(const ScopedTempFile& file,
                          const std::vector<std::string>& der_certs,
                          std::string_view trailer = {}) {
  FileUniquePtr f(fopen(file.path().c_str(), "w"), &fclose);
  OSP_CHECK(f);
  for (const std::string& der : der_certs) {
    const ByteView bytes = ByteViewFromString(der);
    ErrorOr<bssl::UniquePtr<X509>> cert =
        ImportCertificate(bytes.data(), static_cast<int>(bytes.size()));
    OSP_CHECK_EQ(PEM_write_X509(f.get(), cert.value().get()), 1);
  }
  if (!trailer.empty()) {
    OSP_CHECK_EQ(fwrite(trailer.data(), 1, trailer.size(), f.get()),
                 trailer.size());
  }
}

void WritePemPrivateKey(const ScopedTempFile& file, EVP_PKEY* key) {
  FileUniquePtr f(fopen(file.path().c_str(), "w"), &fclose);
  OSP_CHECK(f);
  OSP_CHECK_EQ(
      PEM_write_PrivateKey(f.get(), key, nullptr, nullptr, 0, nullptr, nullptr),
      1);
}

TEST(StaticCredentialsTest, SingleRootCaMintsDeviceChain) {
  // Generate a self-signed root CA certificate and its key, as the receiver's
  // -g option does.
  const bssl::UniquePtr<EVP_PKEY> root_key = GenerateRsaKeyPair();
  ASSERT_TRUE(root_key);
  ErrorOr<bssl::UniquePtr<X509>> root_cert = CreateSelfSignedX509Certificate(
      "Cast Test Root CA", std::chrono::hours(24), *root_key,
      GetWallTimeSinceUnixEpoch(), /* make_ca= */ true);
  ASSERT_TRUE(root_cert.is_value()) << root_cert.error();
  ErrorOr<std::vector<uint8_t>> root_der =
      ExportX509CertificateToDer(*root_cert.value());
  ASSERT_TRUE(root_der.is_value()) << root_der.error();
  const std::string root(root_der.value().begin(), root_der.value().end());

  const ScopedTempFile key_file("root_key.pem");
  const ScopedTempFile cert_file("root.pem");
  WritePemPrivateKey(key_file, root_key.get());
  WritePemCertificates(cert_file, {root});

  ErrorOr<GeneratedCredentials> creds = GenerateCredentials(
      kDeviceCertificateId, key_file.path(), cert_file.path());
  ASSERT_TRUE(creds.is_value()) << creds.error();

  // A new device certificate and intermediate are generated. The root from
  // the file is the trust anchor and is not part of the device chain.
  const DeviceCredentials& device_creds = creds.value().provider->device_creds;
  ASSERT_EQ(2u, device_creds.certs.size());
  EXPECT_NE(root, device_creds.certs[0]);
  EXPECT_NE(root, device_creds.certs[1]);
  EXPECT_TRUE(device_creds.private_key);
  EXPECT_EQ(root_der.value(), creds.value().root_cert_der);
  EXPECT_FALSE(creds.value().provider->tls_cert_der.empty());
  EXPECT_EQ(creds.value().provider->tls_cert_der,
            creds.value().tls_credentials.der_x509_cert);
}

TEST(StaticCredentialsTest, LoadsDeviceChainInLeafFirstOrder) {
  const std::vector<std::string> chain = ReadDeviceChain();
  ASSERT_EQ(3u, chain.size());

  ErrorOr<GeneratedCredentials> creds = GenerateCredentials(
      kDeviceCertificateId, GetTestDataFile("device_key.pem"),
      GetTestDataFile("device_chain.pem"));
  ASSERT_TRUE(creds.is_value()) << creds.error();

  const DeviceCredentials& device_creds = creds.value().provider->device_creds;
  EXPECT_EQ(chain, device_creds.certs);
  EXPECT_TRUE(device_creds.private_key);
  EXPECT_EQ(ToBytes(chain.back()), creds.value().root_cert_der);
  EXPECT_FALSE(creds.value().provider->tls_cert_der.empty());
}

TEST(StaticCredentialsTest, ReordersDeviceChainGivenInRootFirstOrder) {
  const std::vector<std::string> chain = ReadDeviceChain();
  ASSERT_EQ(3u, chain.size());
  const ScopedTempFile reversed_chain_file("reversed_chain.pem");
  WritePemCertificates(reversed_chain_file,
                       std::vector<std::string>(chain.rbegin(), chain.rend()));

  ErrorOr<GeneratedCredentials> creds = GenerateCredentials(
      kDeviceCertificateId, GetTestDataFile("device_key.pem"),
      reversed_chain_file.path());
  ASSERT_TRUE(creds.is_value()) << creds.error();

  // The result is the same as for the leaf-first file.
  EXPECT_EQ(chain, creds.value().provider->device_creds.certs);
  EXPECT_EQ(ToBytes(chain.back()), creds.value().root_cert_der);
}

TEST(StaticCredentialsTest, RejectsMalformedTrailingCertificate) {
  // The three valid certificates of the device chain, followed by a truncated
  // certificate.
  const ScopedTempFile malformed_chain_file("malformed_chain.pem");
  WritePemCertificates(malformed_chain_file, ReadDeviceChain(),
                       kTruncatedPemCertificate);

  ErrorOr<GeneratedCredentials> creds = GenerateCredentials(
      kDeviceCertificateId, GetTestDataFile("device_key.pem"),
      malformed_chain_file.path());
  ASSERT_TRUE(creds.is_error());
  EXPECT_EQ(Error::Code::kParseError, creds.error().code());
}

TEST(StaticCredentialsTest, RejectsPrivateKeyNotMatchingLeafCertificate) {
  // inter_key.pem is the key of the intermediate, which is neither the first
  // nor the last certificate in the file.
  ErrorOr<GeneratedCredentials> creds = GenerateCredentials(
      kDeviceCertificateId, GetTestDataFile("inter_key.pem"),
      GetTestDataFile("device_chain.pem"));
  ASSERT_TRUE(creds.is_error());
  EXPECT_EQ(Error::Code::kParameterInvalid, creds.error().code());
}

TEST(StaticCredentialsTest, RejectsSingleRootCaWithMismatchedPrivateKey) {
  const bssl::UniquePtr<EVP_PKEY> root_key = GenerateRsaKeyPair();
  ASSERT_TRUE(root_key);
  ErrorOr<bssl::UniquePtr<X509>> root_cert = CreateSelfSignedX509Certificate(
      "Cast Test Root CA", std::chrono::hours(24), *root_key,
      GetWallTimeSinceUnixEpoch(), /* make_ca= */ true);
  ASSERT_TRUE(root_cert.is_value()) << root_cert.error();
  ErrorOr<std::vector<uint8_t>> root_der =
      ExportX509CertificateToDer(*root_cert.value());
  ASSERT_TRUE(root_der.is_value()) << root_der.error();
  const std::string root(root_der.value().begin(), root_der.value().end());

  const ScopedTempFile cert_file("root.pem");
  WritePemCertificates(cert_file, {root});

  ErrorOr<GeneratedCredentials> creds =
      GenerateCredentials(kDeviceCertificateId,
                          GetTestDataFile("device_key.pem"), cert_file.path());
  ASSERT_TRUE(creds.is_error());
  EXPECT_EQ(Error::Code::kParameterInvalid, creds.error().code());
}

TEST(StaticCredentialsTest, RejectsDeviceChainWhenPrivateKeyMatchesCaCert) {
  // Generate a CA cert whose private key we hold, and place it at the end of a
  // [leaf, ca] chain. Passing the CA key must be rejected rather than
  // reversing the chain and installing the CA cert as the leaf.
  const bssl::UniquePtr<EVP_PKEY> ca_key = GenerateRsaKeyPair();
  ASSERT_TRUE(ca_key);
  ErrorOr<bssl::UniquePtr<X509>> ca_cert = CreateSelfSignedX509Certificate(
      "Cast Test Root CA", std::chrono::hours(24), *ca_key,
      GetWallTimeSinceUnixEpoch(), /* make_ca= */ true);
  ASSERT_TRUE(ca_cert.is_value()) << ca_cert.error();
  ErrorOr<std::vector<uint8_t>> ca_der =
      ExportX509CertificateToDer(*ca_cert.value());
  ASSERT_TRUE(ca_der.is_value()) << ca_der.error();

  const std::vector<std::string> device_chain = ReadDeviceChain();
  ASSERT_FALSE(device_chain.empty());
  const std::string ca(ca_der.value().begin(), ca_der.value().end());

  const ScopedTempFile key_file("ca_key.pem");
  const ScopedTempFile chain_file("leaf_and_ca.pem");
  WritePemPrivateKey(key_file, ca_key.get());
  WritePemCertificates(chain_file, {device_chain.front(), ca});

  ErrorOr<GeneratedCredentials> creds = GenerateCredentials(
      kDeviceCertificateId, key_file.path(), chain_file.path());
  ASSERT_TRUE(creds.is_error());
  EXPECT_EQ(Error::Code::kParameterInvalid, creds.error().code());
}

}  // namespace
}  // namespace openscreen::cast
