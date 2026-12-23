// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <openssl/evp.h>
#include <openssl/mem.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "cast/common/certificate/testing/test_helpers.h"
#include "cast/common/channel/connection_namespace_handler.h"
#include "cast/common/channel/message_util.h"
#include "cast/common/channel/testing/fake_virtual_connection_policy.h"
#include "cast/common/channel/testing/mock_cast_message_handler.h"
#include "cast/common/channel/virtual_connection.h"
#include "cast/common/channel/virtual_connection_router.h"
#include "cast/common/public/cast_socket.h"
#include "cast/common/public/trust_store.h"
#include "cast/receiver/channel/device_auth_namespace_handler.h"
#include "cast/receiver/channel/static_credentials.h"
#include "cast/receiver/public/receiver_socket_factory.h"
#include "cast/sender/public/sender_socket_factory.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/api/task_runner_deleter.h"
#include "platform/api/tls_connection_factory.h"
#include "platform/base/tls_connect_options.h"
#include "platform/base/tls_credentials.h"
#include "platform/base/tls_listen_options.h"
#include "platform/impl/logging.h"
#include "platform/impl/network_interface.h"
#include "platform/impl/platform_client_posix.h"
#include "testing/util/task_util.h"
#include "util/crypto/certificate_utils.h"
#include "util/osp_logging.h"
#include "util/raw_ptr.h"
#include "util/raw_ref.h"

namespace openscreen::cast {
namespace {

using ::testing::_;
using ::testing::StrictMock;

constexpr char kLogDecorator[] = "--- ";

class ConfigurableVirtualConnectionPolicy final
    : public ConnectionNamespaceHandler::VirtualConnectionPolicy {
 public:
  void set_allow_connections(bool allow) { allow_connections_.store(allow); }

  bool IsConnectionAllowed(
      const VirtualConnection& virtual_conn) const override {
    return allow_connections_.load();
  }

 private:
  std::atomic<bool> allow_connections_{true};
};

}  // namespace

class SenderSocketsClient : public SenderSocketFactory::Client,
                            public VirtualConnectionRouter::SocketErrorHandler {
 public:
  explicit SenderSocketsClient(VirtualConnectionRouter& router)  // NOLINT
      : router_(router) {}
  ~SenderSocketsClient() override = default;

  CastSocket* socket() const { return socket_; }

  // SenderSocketFactory::Client overrides.
  void OnConnected(SenderSocketFactory* factory,
                   const IPEndpoint& endpoint,
                   std::unique_ptr<CastSocket> socket) override {
    OSP_CHECK(!socket_);
    OSP_LOG_INFO << kLogDecorator
                 << "Sender connected to endpoint: " << endpoint;
    socket_ = socket.get();
    router_->TakeSocket(this, std::move(socket));
  }

  void OnError(SenderSocketFactory* factory,
               const IPEndpoint& endpoint,
               const Error& error) override {
    OSP_LOG_FATAL << error;
  }

  // VirtualConnectionRouter::SocketErrorHandler overrides.
  void OnClose(CastSocket* socket) override {
    socket_ = nullptr;
    OnCloseMock(socket);
  }
  void OnError(CastSocket* socket, const Error& error) override {
    socket_ = nullptr;
    OnErrorMock(socket, error);
  }

  MOCK_METHOD(void, OnCloseMock, (CastSocket * socket), ());
  MOCK_METHOD(void, OnErrorMock, (CastSocket * socket, const Error& error), ());

 private:
  const raw_ref<VirtualConnectionRouter> router_;
  std::atomic<CastSocket*> socket_{nullptr};
};

class ReceiverSocketsClient
    : public ReceiverSocketFactory::Client,
      public VirtualConnectionRouter::SocketErrorHandler {
 public:
  explicit ReceiverSocketsClient(VirtualConnectionRouter* router)
      : router_(router) {}
  virtual ~ReceiverSocketsClient() = default;

  const IPEndpoint& endpoint() const { return endpoint_; }
  CastSocket* socket() const { return socket_; }

  // ReceiverSocketFactory::Client overrides.
  void OnConnected(ReceiverSocketFactory* factory,
                   const IPEndpoint& endpoint,
                   std::unique_ptr<CastSocket> socket) override {
    OSP_CHECK(!socket_);
    OSP_LOG_INFO << kLogDecorator
                 << "Receiver got connection from endpoint: " << endpoint;
    endpoint_ = endpoint;
    socket_ = socket.get();
    router_->TakeSocket(this, std::move(socket));
  }

  void OnError(ReceiverSocketFactory* factory, const Error& error) override {
    OSP_LOG_FATAL << error;
  }

  // VirtualConnectionRouter::SocketErrorHandler overrides.
  void OnClose(CastSocket* socket) override {
    socket_ = nullptr;
    OnCloseMock(socket);
  }
  void OnError(CastSocket* socket, const Error& error) override {
    socket_ = nullptr;
    OnErrorMock(socket, error);
  }

  MOCK_METHOD(void, OnCloseMock, (CastSocket * socket), ());
  MOCK_METHOD(void, OnErrorMock, (CastSocket * socket, const Error& error), ());

 private:
  raw_ptr<VirtualConnectionRouter> router_;
  IPEndpoint endpoint_;
  std::atomic<CastSocket*> socket_{nullptr};
};

class CastSocketE2ETest : public ::testing::Test {
 public:
  void SetUp() override {
    PlatformClientPosix::Create(std::chrono::milliseconds(10));
    task_runner_ = &PlatformClientPosix::GetInstance()->GetTaskRunner();

    credentials_ =
        std::move(GenerateCredentialsForTesting("Device ID").value());

    sender_router_ =
        TaskRunnerDeleter::MakeUnique<VirtualConnectionRouter>(*task_runner_);
    sender_connection_handler_ =
        TaskRunnerDeleter::MakeUnique<ConnectionNamespaceHandler>(
            *task_runner_, *sender_router_, sender_vc_policy_);
    sender_client_ =
        std::make_unique<StrictMock<SenderSocketsClient>>(*sender_router_);
    sender_factory_ = TaskRunnerDeleter::MakeUnique<SenderSocketFactory>(
        *task_runner_, *sender_client_, *task_runner_,
        TrustStore::CreateInstanceForTest(credentials_.root_cert_der),
        CastCRLTrustStore::Create());
    sender_tls_factory_ = TaskRunnerDeleter::WrapUnique(
        *task_runner_,
        TlsConnectionFactory::CreateFactory(*sender_factory_, *task_runner_)
            .release());
    sender_factory_->set_factory(sender_tls_factory_.get());

    auth_handler_ = TaskRunnerDeleter::MakeUnique<DeviceAuthNamespaceHandler>(
        *task_runner_, *credentials_.provider);
    receiver_router_ =
        TaskRunnerDeleter::MakeUnique<VirtualConnectionRouter>(*task_runner_);
    receiver_connection_handler_ =
        TaskRunnerDeleter::MakeUnique<ConnectionNamespaceHandler>(
            *task_runner_, *receiver_router_, receiver_vc_policy_);
    receiver_router_->AddHandlerForLocalId(kPlatformReceiverId,
                                           auth_handler_.get());
    receiver_client_ = std::make_unique<StrictMock<ReceiverSocketsClient>>(
        receiver_router_.get());
    receiver_factory_ = TaskRunnerDeleter::MakeUnique<ReceiverSocketFactory>(
        *task_runner_, *receiver_client_, *receiver_router_);
    receiver_tls_factory_ = TaskRunnerDeleter::WrapUnique(
        *task_runner_,
        TlsConnectionFactory::CreateFactory(*receiver_factory_, *task_runner_)
            .release());
  }

  void TearDown() override {
    OSP_LOG_INFO << "Shutting down";
    sender_connection_handler_.reset();
    receiver_connection_handler_.reset();
    sender_router_.reset();
    receiver_router_.reset();
    receiver_tls_factory_.reset();
    receiver_factory_.reset();
    auth_handler_.reset();
    sender_tls_factory_.reset();
    sender_factory_.reset();
    PlatformClientPosix::ShutDown();
  }

 protected:
  IPAddress GetLoopbackV4Address() {
    std::optional<InterfaceInfo> loopback = GetLoopbackInterfaceForTesting();
    OSP_CHECK(loopback);
    IPAddress address = loopback->GetIpAddressV4();
    OSP_CHECK(address);
    return address;
  }

  IPAddress GetLoopbackV6Address() {
    std::optional<InterfaceInfo> loopback = GetLoopbackInterfaceForTesting();
    OSP_CHECK(loopback);
    IPAddress address = loopback->GetIpAddressV6();
    return address;
  }

  void Connect(const IPAddress& address) {
    uint16_t port = 65321;
    OSP_LOG_INFO << kLogDecorator << "Starting socket factories";
    task_runner_->PostTask([this, &address, port]() {
      OSP_LOG_INFO << kLogDecorator << "Receiver TLS factory Listen()";
      receiver_tls_factory_->SetListenCredentials(credentials_.tls_credentials);
      receiver_tls_factory_->Listen(IPEndpoint{address, port},
                                    TlsListenOptions{1u});
    });

    task_runner_->PostTask([this, &address, port]() {
      OSP_LOG_INFO << kLogDecorator << "Sender CastSocket factory Connect()";
      sender_factory_->Connect(IPEndpoint{address, port},
                               SenderSocketFactory::DeviceMediaPolicy::kNone,
                               sender_router_.get());
    });

    WaitForCondition([this]() { return sender_client_->socket(); });
  }

  void ConnectSocketsV4() {
    OSP_LOG_INFO << "Getting loopback IPv4 address";
    IPAddress loopback_address = GetLoopbackV4Address();
    OSP_LOG_INFO << "Connecting CastSockets";
    Connect(loopback_address);
  }

  template <typename SocketClient, typename PeerSocketClient>
  void CloseSocketsFromOneEnd(VirtualConnectionRouter* router,
                              SocketClient* client,
                              PeerSocketClient* peer_client) {
    // TODO(issuetracker.google.com/169967989): Would like to have a symmetric
    // OnClose check.
    EXPECT_CALL(*client, OnCloseMock(client->socket()));
    // Verification of SSL_shutdown (issuetracker.google.com/169966671):
    // If the peer does not call SSL_shutdown during socket closure, BoringSSL
    // will report a protocol error (missing close notify) resulting in
    // Error::Code::kFatalSSLError. The expectation of kSocketClosedFailure
    // here explicitly verifies that SSL_shutdown was called and succeeded.
    EXPECT_CALL(*peer_client, OnErrorMock(peer_client->socket(), _))
        .WillOnce([](CastSocket* socket, const Error& error) {
          EXPECT_EQ(error.code(), Error::Code::kSocketClosedFailure);
        });
    int32_t id = client->socket()->socket_id();
    RunOnTaskRunner(*task_runner_, [id, router]() { router->CloseSocket(id); });
    OSP_LOG_INFO << "Waiting for socket to close";
    WaitForCondition([this]() {
      return !sender_client_->socket() && !receiver_client_->socket();
    });
    EXPECT_FALSE(sender_client_->socket());
    EXPECT_FALSE(receiver_client_->socket());
  }

  bool OpenVirtualConnection(const std::string& sender_id,
                             const std::string& receiver_id) {
    auto promise = std::make_shared<std::promise<bool>>();
    std::future<bool> future = promise->get_future();
    task_runner_->PostTask([this, sender_id, receiver_id, promise]() {
      CastSocket* socket = sender_client_->socket();
      if (!socket) {
        promise->set_value(false);
        return;
      }
      sender_router_->OpenRemoteConnection(
          VirtualConnection{sender_id, receiver_id, socket->socket_id()},
          [promise](bool success) { promise->set_value(success); });
    });
    if (future.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
      ADD_FAILURE() << "Timed out waiting for OpenRemoteConnection("
                    << sender_id << ", " << receiver_id << ")";
      return false;
    }
    return future.get();
  }

  raw_ptr<TaskRunner> task_runner_;

  // NOTE: Sender components.
  FakeVirtualConnectionPolicy sender_vc_policy_;
  std::unique_ptr<VirtualConnectionRouter, TaskRunnerDeleter> sender_router_;
  std::unique_ptr<ConnectionNamespaceHandler, TaskRunnerDeleter>
      sender_connection_handler_;
  std::unique_ptr<StrictMock<SenderSocketsClient>> sender_client_;
  std::unique_ptr<SenderSocketFactory, TaskRunnerDeleter> sender_factory_;
  std::unique_ptr<TlsConnectionFactory, TaskRunnerDeleter> sender_tls_factory_;

  // NOTE: Receiver components.
  ConfigurableVirtualConnectionPolicy receiver_vc_policy_;
  std::unique_ptr<VirtualConnectionRouter, TaskRunnerDeleter> receiver_router_;
  std::unique_ptr<ConnectionNamespaceHandler, TaskRunnerDeleter>
      receiver_connection_handler_;
  GeneratedCredentials credentials_;
  std::unique_ptr<DeviceAuthNamespaceHandler, TaskRunnerDeleter> auth_handler_;
  std::unique_ptr<StrictMock<ReceiverSocketsClient>> receiver_client_;
  std::unique_ptr<ReceiverSocketFactory, TaskRunnerDeleter> receiver_factory_;
  std::unique_ptr<TlsConnectionFactory, TaskRunnerDeleter>
      receiver_tls_factory_;
};

// These test the most basic setup of a complete CastSocket.  This means
// constructing both a SenderSocketFactory and ReceiverSocketFactory, making a
// TLS connection to a known port over the loopback device, and checking device
// authentication.
TEST_F(CastSocketE2ETest, ConnectV4) {
  ConnectSocketsV4();
}

TEST_F(CastSocketE2ETest, ConnectV6) {
  OSP_LOG_INFO << "Getting loopback IPv6 address";
  IPAddress loopback_address = GetLoopbackV6Address();
  if (loopback_address) {
    OSP_LOG_INFO << "Connecting CastSockets";
    Connect(loopback_address);
  } else {
    OSP_LOG_WARN << "Test skipped due to missing IPv6 loopback address";
  }
}

TEST_F(CastSocketE2ETest, SenderClose) {
  ConnectSocketsV4();

  CloseSocketsFromOneEnd(sender_router_.get(), sender_client_.get(),
                         receiver_client_.get());
}

TEST_F(CastSocketE2ETest, ReceiverClose) {
  ConnectSocketsV4();

  CloseSocketsFromOneEnd(receiver_router_.get(), receiver_client_.get(),
                         sender_client_.get());
}

TEST_F(CastSocketE2ETest, VirtualConnection) {
  ConnectSocketsV4();
  ASSERT_TRUE(receiver_client_->socket());

  constexpr char kSenderId[] = "sender-app-1";
  constexpr char kReceiverId[] = "receiver-app-1";
  constexpr char kTestNamespace[] = "urn:x-cast:com.example.e2e";

  MockCastMessageHandler sender_handler;
  MockCastMessageHandler receiver_handler;
  RunOnTaskRunner(*task_runner_, [this, &sender_handler, &receiver_handler,
                                  kSenderId, kReceiverId]() {
    sender_router_->AddHandlerForLocalId(kSenderId, &sender_handler);
    receiver_router_->AddHandlerForLocalId(kReceiverId, &receiver_handler);
  });

  ASSERT_TRUE(OpenVirtualConnection(kSenderId, kReceiverId));

  std::atomic_bool receiver_got_message{false};
  EXPECT_CALL(receiver_handler, OnMessage(receiver_router_.get(), _, _))
      .WillOnce([&receiver_got_message, kSenderId, kReceiverId, kTestNamespace](
                    VirtualConnectionRouter*, CastSocket*,
                    proto::CastMessage message) {
        EXPECT_EQ(message.source_id(), kSenderId);
        EXPECT_EQ(message.destination_id(), kReceiverId);
        EXPECT_EQ(message.namespace_(), kTestNamespace);
        EXPECT_EQ(message.payload_utf8(), "hello receiver");
        receiver_got_message.store(true);
      });

  const int sender_socket_id = sender_client_->socket()->socket_id();
  Error send_err = RunOnTaskRunner(
      *task_runner_,
      [this, sender_socket_id, kSenderId, kReceiverId, kTestNamespace]() {
        return sender_router_->Send(
            VirtualConnection{kSenderId, kReceiverId, sender_socket_id},
            MakeSimpleUTF8Message(kTestNamespace, "hello receiver"));
      });
  ASSERT_TRUE(send_err.ok()) << send_err;
  WaitForCondition(
      [&receiver_got_message]() { return receiver_got_message.load(); });

  std::atomic_bool sender_got_reply{false};
  EXPECT_CALL(sender_handler, OnMessage(sender_router_.get(), _, _))
      .WillOnce([&sender_got_reply, kSenderId, kReceiverId, kTestNamespace](
                    VirtualConnectionRouter*, CastSocket*,
                    proto::CastMessage message) {
        EXPECT_EQ(message.source_id(), kReceiverId);
        EXPECT_EQ(message.destination_id(), kSenderId);
        EXPECT_EQ(message.namespace_(), kTestNamespace);
        EXPECT_EQ(message.payload_utf8(), "hello sender");
        sender_got_reply.store(true);
      });

  const int receiver_socket_id = receiver_client_->socket()->socket_id();
  Error reply_err = RunOnTaskRunner(
      *task_runner_,
      [this, receiver_socket_id, kSenderId, kReceiverId, kTestNamespace]() {
        return receiver_router_->Send(
            VirtualConnection{kReceiverId, kSenderId, receiver_socket_id},
            MakeSimpleUTF8Message(kTestNamespace, "hello sender"));
      });
  ASSERT_TRUE(reply_err.ok()) << reply_err;
  WaitForCondition([&sender_got_reply]() { return sender_got_reply.load(); });

  RunOnTaskRunner(*task_runner_, [this, kSenderId, kReceiverId]() {
    sender_router_->RemoveHandlerForLocalId(kSenderId);
    receiver_router_->RemoveHandlerForLocalId(kReceiverId);
  });
}

TEST_F(CastSocketE2ETest, VirtualConnectionRejectedByPolicy) {
  ConnectSocketsV4();
  ASSERT_TRUE(receiver_client_->socket());

  constexpr char kSenderId[] = "sender-rejected";
  constexpr char kReceiverId[] = "receiver-rejected";

  const int sender_socket_id = RunOnTaskRunner(*task_runner_, [this]() {
    return sender_client_->socket()->socket_id();
  });
  const int receiver_socket_id = RunOnTaskRunner(*task_runner_, [this]() {
    return receiver_client_->socket()->socket_id();
  });

  // When receiver policy rejects a virtual connection, the receiver replies
  // with CLOSE and OpenRemoteConnection fails cleanly on both routers.
  receiver_vc_policy_.set_allow_connections(false);
  EXPECT_FALSE(OpenVirtualConnection(kSenderId, kReceiverId));
  EXPECT_FALSE(RunOnTaskRunner(
      *task_runner_, [this, sender_socket_id, kSenderId, kReceiverId]() {
        return sender_router_
            ->GetConnectionData(
                VirtualConnection{kSenderId, kReceiverId, sender_socket_id})
            .has_value();
      }));
  EXPECT_FALSE(RunOnTaskRunner(
      *task_runner_, [this, receiver_socket_id, kSenderId, kReceiverId]() {
        return receiver_router_
            ->GetConnectionData(
                VirtualConnection{kReceiverId, kSenderId, receiver_socket_id})
            .has_value();
      }));
}

TEST_F(CastSocketE2ETest, CloseShutsDownVirtualConnections) {
  ConnectSocketsV4();
  ASSERT_TRUE(receiver_client_->socket());

  constexpr char kSender1[] = "sender-close-1";
  constexpr char kReceiver1[] = "receiver-close-1";
  constexpr char kSender2[] = "sender-close-2";
  constexpr char kReceiver2[] = "receiver-close-2";

  const int sender_socket_id = RunOnTaskRunner(*task_runner_, [this]() {
    return sender_client_->socket()->socket_id();
  });
  const int receiver_socket_id = RunOnTaskRunner(*task_runner_, [this]() {
    return receiver_client_->socket()->socket_id();
  });

  ASSERT_TRUE(OpenVirtualConnection(kSender1, kReceiver1));
  ASSERT_TRUE(OpenVirtualConnection(kSender2, kReceiver2));

  ASSERT_TRUE(RunOnTaskRunner(
      *task_runner_, [this, sender_socket_id, receiver_socket_id, kSender1,
                      kReceiver1, kSender2, kReceiver2]() {
        return sender_router_->GetConnectionData(
                   VirtualConnection{kSender1, kReceiver1, sender_socket_id}) &&
               sender_router_->GetConnectionData(
                   VirtualConnection{kSender2, kReceiver2, sender_socket_id}) &&
               receiver_router_->GetConnectionData(VirtualConnection{
                   kReceiver1, kSender1, receiver_socket_id}) &&
               receiver_router_->GetConnectionData(
                   VirtualConnection{kReceiver2, kSender2, receiver_socket_id});
      }));

  CloseSocketsFromOneEnd(sender_router_.get(), sender_client_.get(),
                         receiver_client_.get());

  // Closing the socket must tear down all virtual connections on both routers.
  EXPECT_TRUE(RunOnTaskRunner(
      *task_runner_, [this, sender_socket_id, receiver_socket_id, kSender1,
                      kReceiver1, kSender2, kReceiver2]() {
        return !sender_router_->GetConnectionData(
                   VirtualConnection{kSender1, kReceiver1, sender_socket_id}) &&
               !sender_router_->GetConnectionData(
                   VirtualConnection{kSender2, kReceiver2, sender_socket_id}) &&
               !receiver_router_->GetConnectionData(VirtualConnection{
                   kReceiver1, kSender1, receiver_socket_id}) &&
               !receiver_router_->GetConnectionData(
                   VirtualConnection{kReceiver2, kSender2, receiver_socket_id});
      }));
}

}  // namespace openscreen::cast
