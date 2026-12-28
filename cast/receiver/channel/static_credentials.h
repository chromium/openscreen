// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_RECEIVER_CHANNEL_STATIC_CREDENTIALS_H_
#define CAST_RECEIVER_CHANNEL_STATIC_CREDENTIALS_H_

#include <memory>
#include <string>
#include <vector>

#include "cast/receiver/channel/device_auth_namespace_handler.h"
#include "platform/base/error.h"
#include "platform/base/tls_credentials.h"

namespace openscreen::cast {

class StaticCredentialsProvider final
    : public DeviceAuthNamespaceHandler::CredentialsProvider {
 public:
  StaticCredentialsProvider();
  StaticCredentialsProvider(DeviceCredentials device_creds,
                            std::vector<uint8_t> tls_cert_der);

  StaticCredentialsProvider(const StaticCredentialsProvider&) = delete;
  StaticCredentialsProvider(StaticCredentialsProvider&&) noexcept;
  StaticCredentialsProvider& operator=(const StaticCredentialsProvider&) =
      delete;
  StaticCredentialsProvider& operator=(StaticCredentialsProvider&&);
  ~StaticCredentialsProvider();

  ByteView GetCurrentTlsCertAsDer() override {
    return ByteBuffer(tls_cert_der);
  }
  const DeviceCredentials& GetCurrentDeviceCredentials() override {
    return device_creds;
  }

  DeviceCredentials device_creds;
  std::vector<uint8_t> tls_cert_der;
};

struct GeneratedCredentials {
  std::unique_ptr<StaticCredentialsProvider> provider;
  TlsCredentials tls_credentials;

  // The last certificate of the device certificate chain, DER-encoded. This is
  // only a root certificate if the chain passed to GenerateCredentials() ends
  // with one. See GenerateCredentials() below.
  std::vector<uint8_t> root_cert_der;
};

// Generates a private key and root TLS server certificate for use with cast
// sockets.
void GenerateDeveloperCredentialsToFile();

// Generates a valid set of credentials for use with cast sockets/TLS.
// `server_certificate_path` may contain either a single self-signed root CA
// certificate (matching `private_key_path`) or a PEM device certificate chain
// (`[leaf, intermediates...]`) whose leaf certificate matches
// `private_key_path`.
//
// For a single root CA certificate, a new intermediate and device certificate
// named `device_certificate_id` are generated, and `root_cert_der` is that
// root.
//
// For a device certificate chain, the certificates are used as given and
// `device_certificate_id` is ignored. A chain given in the opposite order
// (leaf last) is reversed. `root_cert_der` is the last certificate in the
// chain after any reordering, so it is an intermediate rather than a root if
// the file does not include the root. Callers that use `root_cert_der` as a
// trust anchor must include the root in the file.
//
// Returns an error if any certificate in the file is malformed, if the
// private key matches neither the first nor the last certificate, or if the
// matched leaf certificate in a device chain is a CA certificate.
ErrorOr<GeneratedCredentials> GenerateCredentials(
    const std::string& device_certificate_id,
    const std::string& private_key_path,
    const std::string& server_certificate_path);

ErrorOr<GeneratedCredentials> GenerateCredentialsForTesting(
    const std::string& device_certificate_id);

}  // namespace openscreen::cast

#endif  // CAST_RECEIVER_CHANNEL_STATIC_CREDENTIALS_H_
