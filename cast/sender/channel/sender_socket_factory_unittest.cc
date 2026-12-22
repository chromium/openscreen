// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "cast/sender/public/sender_socket_factory.h"

#include <openssl/evp.h>
#include <openssl/x509.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cast/common/certificate/cast_cert_validator.h"
#include "cast/common/channel/message_framer.h"
#include "cast/common/channel/message_util.h"
#include "cast/common/channel/proto/cast_channel.pb.h"
#include "cast/common/channel/testing/fake_cast_socket.h"
#include "cast/common/public/trust_store.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/api/time.h"
#include "platform/api/tls_connection_factory.h"
#include "platform/base/ip_address.h"
#include "platform/base/tls_connect_options.h"
#include "platform/base/tls_credentials.h"
#include "platform/base/tls_listen_options.h"
#include "platform/test/fake_clock.h"
#include "platform/test/fake_task_runner.h"
#include "platform/test/mock_tls_connection.h"
#include "util/crypto/certificate_utils.h"
#include "util/crypto/digest_sign.h"
#include "util/osp_logging.h"

namespace openscreen::cast {
namespace {

using ::testing::_;
using ::testing::StrictMock;

class MockTlsConnectionFactory : public TlsConnectionFactory {
 public:
  MOCK_METHOD(void,
              Connect,
              (const IPEndpoint& remote_address,
               const TlsConnectOptions& options),
              (override));
  MOCK_METHOD(void,
              SetListenCredentials,
              (const TlsCredentials& credentials),
              (override));
  MOCK_METHOD(void,
              Listen,
              (const IPEndpoint& local_address,
               const TlsListenOptions& options),
              (override));
};

class MockSenderSocketFactoryClient : public SenderSocketFactory::Client {
 public:
  MOCK_METHOD(void,
              OnConnected,
              (SenderSocketFactory * factory,
               const IPEndpoint& endpoint,
               std::unique_ptr<CastSocket> socket),
              (override));
  MOCK_METHOD(void,
              OnError,
              (SenderSocketFactory * factory,
               const IPEndpoint& endpoint,
               const Error& error),
              (override));
};

struct TestDeviceAuthMaterial {
  std::vector<uint8_t> root_cert_der;
  std::string device_cert_der;
  bssl::UniquePtr<EVP_PKEY> device_key;
  std::vector<uint8_t> tls_peer_cert_der;
};

TestDeviceAuthMaterial GenerateTestDeviceAuthMaterial() {
  TestDeviceAuthMaterial out;
  const std::chrono::seconds now = GetWallTimeSinceUnixEpoch();

  bssl::UniquePtr<EVP_PKEY> root_key = GenerateRsaKeyPair(2048);
  OSP_CHECK(root_key);
  ErrorOr<bssl::UniquePtr<X509>> root_cert = CreateSelfSignedX509Certificate(
      "Test Cast Root CA", std::chrono::hours(24 * 365), *root_key,
      now - std::chrono::hours(24), /*make_ca=*/true);
  OSP_CHECK(root_cert);

  out.device_key = GenerateRsaKeyPair(2048);
  OSP_CHECK(out.device_key);
  ErrorOr<bssl::UniquePtr<X509>> device_cert = CreateSelfSignedX509Certificate(
      "Test Cast Device", std::chrono::hours(24 * 30), *out.device_key,
      now - std::chrono::hours(24), /*make_ca=*/false, root_cert.value().get(),
      root_key.get());
  OSP_CHECK(device_cert);

  bssl::UniquePtr<EVP_PKEY> tls_key = GenerateRsaKeyPair(2048);
  OSP_CHECK(tls_key);
  ErrorOr<bssl::UniquePtr<X509>> tls_cert = CreateSelfSignedX509Certificate(
      "Test TLS Peer", std::chrono::hours(24 * 2), *tls_key,
      now - std::chrono::hours(1), /*make_ca=*/false);
  OSP_CHECK(tls_cert);

  ErrorOr<std::vector<uint8_t>> root_der =
      ExportX509CertificateToDer(*root_cert.value());
  OSP_CHECK(root_der);
  out.root_cert_der = std::move(root_der.value());

  ErrorOr<std::vector<uint8_t>> device_der =
      ExportX509CertificateToDer(*device_cert.value());
  OSP_CHECK(device_der);
  out.device_cert_der.assign(device_der.value().begin(),
                             device_der.value().end());

  ErrorOr<std::vector<uint8_t>> tls_der =
      ExportX509CertificateToDer(*tls_cert.value());
  OSP_CHECK(tls_der);
  out.tls_peer_cert_der = std::move(tls_der.value());

  return out;
}

std::vector<uint8_t> BuildSignedAuthReplyFrame(
    const TestDeviceAuthMaterial& material,
    const std::string& sender_nonce) {
  std::vector<uint8_t> to_sign;
  to_sign.reserve(sender_nonce.size() + material.tls_peer_cert_der.size());
  to_sign.insert(to_sign.end(), sender_nonce.begin(), sender_nonce.end());
  to_sign.insert(to_sign.end(), material.tls_peer_cert_der.begin(),
                 material.tls_peer_cert_der.end());

  ErrorOr<std::string> sig =
      SignData(EVP_sha256(), material.device_key.get(), to_sign);
  OSP_CHECK(sig);

  proto::DeviceAuthMessage auth_message;
  proto::AuthResponse* response = auth_message.mutable_response();
  response->set_client_auth_certificate(material.device_cert_der);
  response->set_signature(std::move(sig.value()));
  response->set_sender_nonce(sender_nonce);
  response->set_hash_algorithm(proto::SHA256);

  proto::CastMessage reply;
  reply.set_protocol_version(proto::CastMessage_ProtocolVersion_CASTV2_1_0);
  reply.set_source_id(kPlatformReceiverId);
  reply.set_destination_id(kPlatformSenderId);
  reply.set_namespace_(kAuthNamespace);
  reply.set_payload_type(proto::CastMessage_PayloadType_BINARY);
  OSP_CHECK(auth_message.SerializeToString(reply.mutable_payload_binary()));

  ErrorOr<std::vector<uint8_t>> serialized =
      message_serialization::Serialize(reply);
  OSP_CHECK(serialized);
  return std::move(serialized.value());
}

std::string ExtractSenderNonceFromChallengeFrame(ByteView frame_bytes) {
  ErrorOr<message_serialization::DeserializeResult> deser =
      message_serialization::TryDeserialize(frame_bytes);
  OSP_CHECK(deser);
  proto::DeviceAuthMessage auth_message;
  OSP_CHECK(
      auth_message.ParseFromString(deser.value().message.payload_binary()));
  OSP_CHECK(auth_message.has_challenge());
  return auth_message.challenge().sender_nonce();
}

class SenderSocketFactoryTest : public ::testing::Test {
 public:
  SenderSocketFactoryTest()
      : clock_(Clock::now()),
        task_runner_(clock_),
        auth_material_(GenerateTestDeviceAuthMaterial()),
        factory_(
            client_,
            task_runner_,
            TrustStore::CreateInstanceForTest(auth_material_.root_cert_der),
            CastCRLTrustStore::Create(),
            &FakeClock::now) {
    factory_.set_factory(&tls_factory_);
  }

  void TearDown() override { task_runner_.RunTasksUntilIdle(); }

 protected:
  const IPEndpoint local_endpoint_{{10, 0, 1, 7}, 1234};
  const IPEndpoint remote_endpoint_{{10, 0, 1, 9}, 8009};

  FakeClock clock_;
  FakeTaskRunner task_runner_;
  TestDeviceAuthMaterial auth_material_;
  StrictMock<MockSenderSocketFactoryClient> client_;
  StrictMock<MockTlsConnectionFactory> tls_factory_;
  MockCastSocketClient socket_client_;
  SenderSocketFactory factory_;
};

TEST_F(SenderSocketFactoryTest, ConnectTimeoutDuringTlsHandshake) {
  factory_.set_connect_timeout(std::chrono::seconds(5));
  EXPECT_CALL(tls_factory_, Connect(remote_endpoint_, _)).Times(1);

  factory_.Connect(remote_endpoint_,
                   SenderSocketFactory::DeviceMediaPolicy::kNone,
                   &socket_client_);

  // Still pending before deadline.
  clock_.Advance(std::chrono::seconds(4));

  // Fires kCastV2ConnectTimeout at the deadline.
  EXPECT_CALL(client_, OnError(&factory_, remote_endpoint_,
                               Error(Error::Code::kCastV2ConnectTimeout)))
      .Times(1);
  clock_.Advance(std::chrono::seconds(1));

  // A late TLS OnConnected after timeout is ignored without notifying client_.
  auto late_conn =
      std::make_unique<MockTlsConnection>(local_endpoint_, remote_endpoint_);
  factory_.OnConnected(&tls_factory_, auth_material_.tls_peer_cert_der,
                       std::move(late_conn));
}

TEST_F(SenderSocketFactoryTest, ConnectTimeoutDuringAuthHandshake) {
  factory_.set_connect_timeout(std::chrono::seconds(5));
  EXPECT_CALL(tls_factory_, Connect(remote_endpoint_, _)).Times(1);

  factory_.Connect(remote_endpoint_,
                   SenderSocketFactory::DeviceMediaPolicy::kNone,
                   &socket_client_);

  // TLS handshake finishes after 2 seconds; auth challenge is sent.
  clock_.Advance(std::chrono::seconds(2));
  auto conn =
      std::make_unique<MockTlsConnection>(local_endpoint_, remote_endpoint_);
  EXPECT_CALL(*conn, Send(_)).WillOnce(::testing::Return(true));
  factory_.OnConnected(&tls_factory_, auth_material_.tls_peer_cert_der,
                       std::move(conn));

  // 4 seconds total elapsed: still within the 5-second overall budget.
  clock_.Advance(std::chrono::seconds(2));

  // 5 seconds total elapsed without an auth reply: times out cleanly.
  EXPECT_CALL(client_, OnError(&factory_, remote_endpoint_,
                               Error(Error::Code::kCastV2ConnectTimeout)))
      .Times(1);
  clock_.Advance(std::chrono::seconds(1));
}

TEST_F(SenderSocketFactoryTest, SuccessfulAuthCancelsConnectTimeout) {
  factory_.set_connect_timeout(std::chrono::seconds(5));
  EXPECT_CALL(tls_factory_, Connect(remote_endpoint_, _)).Times(1);

  factory_.Connect(remote_endpoint_,
                   SenderSocketFactory::DeviceMediaPolicy::kNone,
                   &socket_client_);

  auto conn =
      std::make_unique<MockTlsConnection>(local_endpoint_, remote_endpoint_);
  MockTlsConnection* conn_ptr = conn.get();
  std::string challenge_nonce;
  EXPECT_CALL(*conn, Send(_)).WillOnce([&challenge_nonce](ByteView data) {
    challenge_nonce = ExtractSenderNonceFromChallengeFrame(data);
    return true;
  });

  factory_.OnConnected(&tls_factory_, auth_material_.tls_peer_cert_der,
                       std::move(conn));

  std::unique_ptr<CastSocket> connected_socket;
  EXPECT_CALL(client_, OnConnected(&factory_, remote_endpoint_, _))
      .WillOnce([&connected_socket](SenderSocketFactory*, const IPEndpoint&,
                                    std::unique_ptr<CastSocket> socket) {
        connected_socket = std::move(socket);
      });
  conn_ptr->OnRead(BuildSignedAuthReplyFrame(auth_material_, challenge_nonce));
  ASSERT_TRUE(connected_socket);

  // Advancing past the original deadline must not trigger a timeout error.
  clock_.Advance(std::chrono::seconds(10));
}

TEST_F(SenderSocketFactoryTest, CrlPolicyRequiredRejectsMissingCrl) {
  factory_.set_crl_policy(CRLPolicy::kCrlRequired);
  EXPECT_CALL(tls_factory_, Connect(remote_endpoint_, _)).Times(1);

  factory_.Connect(remote_endpoint_,
                   SenderSocketFactory::DeviceMediaPolicy::kNone,
                   &socket_client_);

  auto conn =
      std::make_unique<MockTlsConnection>(local_endpoint_, remote_endpoint_);
  MockTlsConnection* conn_ptr = conn.get();
  std::string challenge_nonce;
  EXPECT_CALL(*conn, Send(_)).WillOnce([&challenge_nonce](ByteView data) {
    challenge_nonce = ExtractSenderNonceFromChallengeFrame(data);
    return true;
  });

  factory_.OnConnected(&tls_factory_, auth_material_.tls_peer_cert_der,
                       std::move(conn));

  EXPECT_CALL(client_, OnError(&factory_, remote_endpoint_, _))
      .WillOnce(
          [](SenderSocketFactory*, const IPEndpoint&, const Error& error) {
            EXPECT_EQ(error.code(), Error::Code::kErrCrlInvalid);
          });
  conn_ptr->OnRead(BuildSignedAuthReplyFrame(auth_material_, challenge_nonce));
}

TEST_F(SenderSocketFactoryTest,
       LateFailureAfterConnectTimeoutDoesNotAbortRetry) {
  factory_.set_connect_timeout(std::chrono::seconds(5));
  EXPECT_CALL(tls_factory_, Connect(remote_endpoint_, _)).Times(2);

  factory_.Connect(remote_endpoint_,
                   SenderSocketFactory::DeviceMediaPolicy::kNone,
                   &socket_client_);

  EXPECT_CALL(client_, OnError(&factory_, remote_endpoint_,
                               Error(Error::Code::kCastV2ConnectTimeout)))
      .Times(1);
  clock_.Advance(std::chrono::seconds(5));

  // Retry immediately after timeout.
  factory_.Connect(remote_endpoint_,
                   SenderSocketFactory::DeviceMediaPolicy::kNone,
                   &socket_client_);

  // Late failure from the timed-out attempt must not fail the active retry.
  factory_.OnConnectionFailed(&tls_factory_, remote_endpoint_);

  auto conn =
      std::make_unique<MockTlsConnection>(local_endpoint_, remote_endpoint_);
  MockTlsConnection* conn_ptr = conn.get();
  std::string challenge_nonce;
  EXPECT_CALL(*conn, Send(_)).WillOnce([&challenge_nonce](ByteView data) {
    challenge_nonce = ExtractSenderNonceFromChallengeFrame(data);
    return true;
  });
  factory_.OnConnected(&tls_factory_, auth_material_.tls_peer_cert_der,
                       std::move(conn));

  std::unique_ptr<CastSocket> connected_socket;
  EXPECT_CALL(client_, OnConnected(&factory_, remote_endpoint_, _))
      .WillOnce([&connected_socket](SenderSocketFactory*, const IPEndpoint&,
                                    std::unique_ptr<CastSocket> socket) {
        connected_socket = std::move(socket);
      });
  conn_ptr->OnRead(BuildSignedAuthReplyFrame(auth_material_, challenge_nonce));
  EXPECT_TRUE(connected_socket);
}

TEST_F(SenderSocketFactoryTest, AuthTimeoutDestroysSocketBeforeOnError) {
  class TrackedMockTlsConnection final : public MockTlsConnection {
   public:
    TrackedMockTlsConnection(const IPEndpoint& local,
                             const IPEndpoint& remote,
                             bool* destroyed)
        : MockTlsConnection(local, remote), destroyed_(destroyed) {}
    ~TrackedMockTlsConnection() override { *destroyed_ = true; }

   private:
    bool* destroyed_;
  };

  auto owned_factory = std::make_unique<SenderSocketFactory>(
      client_, task_runner_,
      TrustStore::CreateInstanceForTest(auth_material_.root_cert_der),
      CastCRLTrustStore::Create(), &FakeClock::now);
  owned_factory->set_factory(&tls_factory_);
  owned_factory->set_connect_timeout(std::chrono::seconds(5));

  EXPECT_CALL(tls_factory_, Connect(remote_endpoint_, _)).Times(1);
  owned_factory->Connect(remote_endpoint_,
                         SenderSocketFactory::DeviceMediaPolicy::kNone,
                         &socket_client_);

  bool conn_destroyed = false;
  auto conn = std::make_unique<TrackedMockTlsConnection>(
      local_endpoint_, remote_endpoint_, &conn_destroyed);
  EXPECT_CALL(*conn, Send(_)).WillOnce(::testing::Return(true));
  owned_factory->OnConnected(&tls_factory_, auth_material_.tls_peer_cert_der,
                             std::move(conn));
  EXPECT_FALSE(conn_destroyed);

  EXPECT_CALL(client_, OnError(owned_factory.get(), remote_endpoint_,
                               Error(Error::Code::kCastV2ConnectTimeout)))
      .WillOnce([&](SenderSocketFactory*, const IPEndpoint&, const Error&) {
        EXPECT_TRUE(conn_destroyed);
        owned_factory.reset();
      });
  clock_.Advance(std::chrono::seconds(5));
  EXPECT_FALSE(owned_factory);
}

TEST_F(SenderSocketFactoryTest, SetCrlPolicyRejectsRequiredWithFallback) {
  EXPECT_DEATH_IF_SUPPORTED(
      factory_.set_crl_policy(CRLPolicy::kCrlRequiredWithFallback), "");
}

}  // namespace
}  // namespace openscreen::cast
