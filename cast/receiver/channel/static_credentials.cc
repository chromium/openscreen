// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/receiver/channel/static_credentials.h"

#include <openssl/err.h>
#include <openssl/mem.h>
#include <openssl/pem.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "platform/base/tls_credentials.h"
#include "util/crypto/certificate_utils.h"
#include "util/crypto/openssl_util.h"
#include "util/osp_logging.h"

namespace openscreen::cast {
namespace {
using FileUniquePtr = std::unique_ptr<FILE, decltype(&fclose)>;

constexpr char kGeneratedRootCertificateName[] =
    "generated_root_cast_receiver.crt";
constexpr char kGeneratedPrivateKey[] = "generated_root_cast_receiver.key";
// Lifetime of every generated certificate: the root, intermediate, device and
// TLS certificates. Some senders reject a self-signed TLS certificate that is
// valid for longer than 48 hours.
constexpr std::chrono::hours kCertificateDuration{24};

// Generates a new RSA key pair and a self-signed TLS certificate for it.
ErrorOr<TlsCredentials> GenerateTlsCredentials() {
  bssl::UniquePtr<EVP_PKEY> tls_key = GenerateRsaKeyPair();
  OSP_CHECK(tls_key);
  OSP_CHECK_EQ(EVP_PKEY_id(tls_key.get()), EVP_PKEY_RSA);
  ErrorOr<bssl::UniquePtr<X509>> tls_cert_or_error =
      CreateSelfSignedX509Certificate("Test Device TLS", kCertificateDuration,
                                      *tls_key, GetWallTimeSinceUnixEpoch());
  if (!tls_cert_or_error) {
    return tls_cert_or_error.error();
  }

  RSA* rsa_key = EVP_PKEY_get0_RSA(tls_key.get());
  size_t pkey_len = 0;
  uint8_t* pkey_bytes = nullptr;
  OSP_CHECK(RSA_private_key_to_bytes(&pkey_bytes, &pkey_len, rsa_key));
  OSP_CHECK_GT(pkey_len, 0u);
  std::vector<uint8_t> tls_key_serial(pkey_bytes, pkey_bytes + pkey_len);
  OPENSSL_free(pkey_bytes);

  pkey_len = 0;
  pkey_bytes = nullptr;
  OSP_CHECK(RSA_public_key_to_bytes(&pkey_bytes, &pkey_len, rsa_key));
  OSP_CHECK_GT(pkey_len, 0u);
  std::vector<uint8_t> tls_pub_serial(pkey_bytes, pkey_bytes + pkey_len);
  OPENSSL_free(pkey_bytes);

  ErrorOr<std::vector<uint8_t>> tls_cert_serial =
      ExportX509CertificateToDer(*tls_cert_or_error.value());
  if (!tls_cert_serial) {
    return tls_cert_serial.error();
  }

  return TlsCredentials{std::move(tls_key_serial), std::move(tls_pub_serial),
                        std::move(tls_cert_serial.value())};
}

// Generates new TLS credentials and bundles them with `device_creds` and
// `root_cert_der`.
ErrorOr<GeneratedCredentials> MakeGeneratedCredentials(
    DeviceCredentials device_creds,
    std::vector<uint8_t> root_cert_der) {
  ErrorOr<TlsCredentials> tls_creds = GenerateTlsCredentials();
  if (!tls_creds) {
    return tls_creds.error();
  }

  auto provider = std::make_unique<StaticCredentialsProvider>(
      std::move(device_creds), tls_creds.value().der_x509_cert);
  return GeneratedCredentials{std::move(provider), std::move(tls_creds.value()),
                              std::move(root_cert_der)};
}

ErrorOr<GeneratedCredentials> GenerateCredentials(
    std::string device_certificate_id,
    EVP_PKEY* root_key,
    X509* root_cert) {
  OSP_CHECK(root_key);
  OSP_CHECK(root_cert);
  bssl::UniquePtr<EVP_PKEY> intermediate_key = GenerateRsaKeyPair();
  bssl::UniquePtr<EVP_PKEY> device_key = GenerateRsaKeyPair();
  OSP_CHECK(intermediate_key);
  OSP_CHECK(device_key);

  ErrorOr<bssl::UniquePtr<X509>> intermediate_cert_or_error =
      CreateSelfSignedX509Certificate(
          "Cast Intermediate", kCertificateDuration, *intermediate_key,
          GetWallTimeSinceUnixEpoch(), true, root_cert, root_key);
  OSP_CHECK(intermediate_cert_or_error);
  bssl::UniquePtr<X509> intermediate_cert =
      std::move(intermediate_cert_or_error.value());

  ErrorOr<bssl::UniquePtr<X509>> device_cert_or_error =
      CreateSelfSignedX509Certificate(
          device_certificate_id, kCertificateDuration, *device_key,
          GetWallTimeSinceUnixEpoch(), false, intermediate_cert.get(),
          intermediate_key.get());
  OSP_CHECK(device_cert_or_error);
  bssl::UniquePtr<X509> device_cert = std::move(device_cert_or_error.value());

  // Device cert chain plumbing + serialization.
  DeviceCredentials device_creds;
  device_creds.private_key = std::move(device_key);

  int cert_length = i2d_X509(device_cert.get(), nullptr);
  std::string cert_serial(cert_length, 0);
  uint8_t* out = reinterpret_cast<uint8_t*>(&cert_serial[0]);
  i2d_X509(device_cert.get(), &out);
  device_creds.certs.emplace_back(std::move(cert_serial));

  cert_length = i2d_X509(intermediate_cert.get(), nullptr);
  cert_serial.resize(cert_length);
  out = reinterpret_cast<uint8_t*>(&cert_serial[0]);
  i2d_X509(intermediate_cert.get(), &out);
  device_creds.certs.emplace_back(std::move(cert_serial));

  cert_length = i2d_X509(root_cert, nullptr);
  std::vector<uint8_t> trust_anchor_der(cert_length);
  out = &trust_anchor_der[0];
  i2d_X509(root_cert, &out);

  return MakeGeneratedCredentials(std::move(device_creds),
                                  std::move(trust_anchor_der));
}

ErrorOr<GeneratedCredentials> GenerateCredentialsFromDeviceChain(
    bssl::UniquePtr<EVP_PKEY> private_key,
    std::vector<bssl::UniquePtr<X509>> x509_chain) {
  OSP_CHECK(private_key);
  OSP_CHECK(!x509_chain.empty());

  if (X509_check_private_key(x509_chain.front().get(), private_key.get()) !=
      1) {
    ClearOpenSSLERRStack(CURRENT_LOCATION);
    if (x509_chain.size() > 1 &&
        X509_check_private_key(x509_chain.back().get(), private_key.get()) ==
            1) {
      std::reverse(x509_chain.begin(), x509_chain.end());
    } else {
      ClearOpenSSLERRStack(CURRENT_LOCATION);
      return Error(Error::Code::kParameterInvalid,
                   "Private key does not match leaf certificate in chain");
    }
  }
  if (X509_check_ca(x509_chain.front().get()) == 1) {
    return Error(
        Error::Code::kParameterInvalid,
        "Leaf certificate in device chain must not be a CA certificate");
  }

  DeviceCredentials device_creds;
  device_creds.certs.reserve(x509_chain.size());
  for (const bssl::UniquePtr<X509>& cert : x509_chain) {
    ErrorOr<std::vector<uint8_t>> der = ExportX509CertificateToDer(*cert);
    if (!der) {
      return der.error();
    }
    device_creds.certs.emplace_back(der.value().begin(), der.value().end());
  }
  device_creds.private_key = std::move(private_key);

  // The last certificate in the chain is reported as the root.
  const std::string& last_cert = device_creds.certs.back();
  std::vector<uint8_t> root_cert_der(last_cert.begin(), last_cert.end());
  return MakeGeneratedCredentials(std::move(device_creds),
                                  std::move(root_cert_der));
}

bssl::UniquePtr<EVP_PKEY> GeneratePrivateKey() {
  bssl::UniquePtr<EVP_PKEY> root_key = GenerateRsaKeyPair();
  OSP_CHECK(root_key);
  return root_key;
}

bssl::UniquePtr<X509> GenerateRootCert(const EVP_PKEY& root_key) {
  ErrorOr<bssl::UniquePtr<X509>> root_cert_or_error =
      CreateSelfSignedX509Certificate("Cast Root CA", kCertificateDuration,
                                      root_key, GetWallTimeSinceUnixEpoch(),
                                      true);
  OSP_CHECK(root_cert_or_error);
  return std::move(root_cert_or_error.value());
}

ErrorOr<GeneratedCredentials> GenerateCredentialsInternal(
    const std::string& device_certificate_id,
    const std::string& private_key_path,
    const std::string& server_certificate_path) {
  if (private_key_path.empty() || server_certificate_path.empty()) {
    return Error(Error::Code::kParameterInvalid,
                 "Missing either private key or server certificate");
  }

  FileUniquePtr key_file(fopen(private_key_path.c_str(), "r"), &fclose);
  if (!key_file) {
    return Error(Error::Code::kParameterInvalid,
                 "Missing private key file path");
  }

  bssl::UniquePtr<EVP_PKEY> private_key(PEM_read_PrivateKey(
      key_file.get(), nullptr /* x */, nullptr /* cb */, nullptr /* u */));
  if (!private_key) {
    return Error(Error::Code::kParseError, "Failed to parse private key file");
  }

  FileUniquePtr cert_file(fopen(server_certificate_path.c_str(), "r"), &fclose);
  if (!cert_file) {
    return Error(Error::Code::kParameterInvalid,
                 "Missing server certificate file path");
  }

  std::vector<bssl::UniquePtr<X509>> x509_chain;
  while (bssl::UniquePtr<X509> cert{PEM_read_X509(
      cert_file.get(), nullptr /* x */, nullptr /* cb */, nullptr /* u */)}) {
    x509_chain.push_back(std::move(cert));
  }
  // PEM_read_X509 pushes PEM_R_NO_START_LINE on normal EOF; any other error
  // indicates a malformed or truncated certificate block.
  const uint32_t last_error = ERR_peek_last_error();
  ClearOpenSSLERRStack(CURRENT_LOCATION);
  if (ERR_GET_LIB(last_error) != ERR_LIB_PEM ||
      ERR_GET_REASON(last_error) != PEM_R_NO_START_LINE || x509_chain.empty()) {
    return Error(Error::Code::kParseError,
                 "Failed to parse server certificate");
  }

  // Single CA root certificate (-g): mint ephemeral intermediate + leaf chain
  // anchored to the developer root CA.
  if (x509_chain.size() == 1 && X509_check_ca(x509_chain.front().get()) == 1) {
    if (X509_check_private_key(x509_chain.front().get(), private_key.get()) !=
        1) {
      ClearOpenSSLERRStack(CURRENT_LOCATION);
      return Error(Error::Code::kParameterInvalid,
                   "Private key does not match root CA certificate");
    }
    return GenerateCredentials(device_certificate_id, private_key.get(),
                               x509_chain.front().get());
  }

  // Multi-certificate chain or non-CA leaf certificate: load the supplied
  // [leaf, intermediates...] chain directly for Cast DeviceAuth.
  return GenerateCredentialsFromDeviceChain(std::move(private_key),
                                            std::move(x509_chain));
}

}  // namespace

StaticCredentialsProvider::StaticCredentialsProvider() = default;
StaticCredentialsProvider::StaticCredentialsProvider(
    DeviceCredentials device_creds,
    std::vector<uint8_t> tls_cert_der)
    : device_creds(std::move(device_creds)),
      tls_cert_der(std::move(tls_cert_der)) {}

StaticCredentialsProvider::StaticCredentialsProvider(
    StaticCredentialsProvider&&) noexcept = default;
StaticCredentialsProvider& StaticCredentialsProvider::operator=(
    StaticCredentialsProvider&&) = default;
StaticCredentialsProvider::~StaticCredentialsProvider() = default;

void GenerateDeveloperCredentialsToFile() {
  bssl::UniquePtr<EVP_PKEY> root_key = GeneratePrivateKey();
  bssl::UniquePtr<X509> root_cert = GenerateRootCert(*root_key);

  FileUniquePtr f(fopen(kGeneratedPrivateKey, "w"), &fclose);
  if (PEM_write_PrivateKey(f.get(), root_key.get(), nullptr, nullptr, 0, 0,
                           nullptr) != 1) {
    OSP_LOG_ERROR << "Failed to write private key, check permissions?";
    return;
  }
  OSP_LOG_INFO << "Generated new private key for session: ./"
               << kGeneratedPrivateKey;

  FileUniquePtr cert_file(fopen(kGeneratedRootCertificateName, "w"), &fclose);
  if (PEM_write_X509(cert_file.get(), root_cert.get()) != 1) {
    OSP_LOG_ERROR << "Failed to write root certificate, check permissions?";
    return;
  }
  OSP_LOG_INFO << "Generated new root certificate for session: ./"
               << kGeneratedRootCertificateName;
}

ErrorOr<GeneratedCredentials> GenerateCredentialsForTesting(
    const std::string& device_certificate_id) {
  bssl::UniquePtr<EVP_PKEY> root_key = GeneratePrivateKey();
  bssl::UniquePtr<X509> root_cert = GenerateRootCert(*root_key);
  return GenerateCredentials(device_certificate_id, root_key.get(),
                             root_cert.get());
}

ErrorOr<GeneratedCredentials> GenerateCredentials(
    const std::string& device_certificate_id,
    const std::string& private_key_path,
    const std::string& server_certificate_path) {
  ErrorOr<GeneratedCredentials> creds = GenerateCredentialsInternal(
      device_certificate_id, private_key_path, server_certificate_path);
  if (!creds) {
    ClearOpenSSLERRStack(CURRENT_LOCATION);
  }
  return creds;
}

}  // namespace openscreen::cast
