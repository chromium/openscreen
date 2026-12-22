// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CAST_SENDER_PUBLIC_SENDER_SOCKET_FACTORY_H_
#define CAST_SENDER_PUBLIC_SENDER_SOCKET_FACTORY_H_

#include <cstddef>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "cast/common/public/cast_socket.h"
#include "cast/common/public/certificate_types.h"
#include "cast/common/public/parsed_certificate.h"
#include "platform/api/task_runner.h"
#include "platform/api/task_runner_deleter.h"
#include "platform/api/time.h"
#include "platform/api/tls_connection_factory.h"
#include "platform/base/ip_address.h"
#include "util/alarm.h"
#include "util/flat_map.h"
#include "util/raw_ptr.h"
#include "util/raw_ref.h"

namespace openscreen::cast {

class AuthContext;
class TrustStore;

class SenderSocketFactory final : public TlsConnectionFactory::Client,
                                  public CastSocket::Client {
 public:
  class Client {
   public:
    virtual void OnConnected(SenderSocketFactory* factory,
                             const IPEndpoint& endpoint,
                             std::unique_ptr<CastSocket> socket) = 0;
    virtual void OnError(SenderSocketFactory* factory,
                         const IPEndpoint& endpoint,
                         const Error& error) = 0;

   protected:
    virtual ~Client();
  };

  enum class DeviceMediaPolicy {
    kNone = 0,
    kAudioOnly,
    kIncludesVideo,
  };

  // `client` and `task_runner` must outlive `this`.  If no trust stores are
  // passed, the default production certificates are used.
  SenderSocketFactory(Client& client, TaskRunner& task_runner);
  SenderSocketFactory(Client& client,
                      TaskRunner& task_runner,
                      std::unique_ptr<TrustStore> cast_trust_store,
                      std::unique_ptr<TrustStore> crl_trust_store,
                      ClockNowFunctionPtr now_function = &Clock::now);
  ~SenderSocketFactory();

  // `factory` cannot be nullptr and must outlive `this`.
  void set_factory(TlsConnectionFactory* factory);

  // Configures the CRL revocation policy enforced during device authentication
  // for subsequent connections. Defaults to CRLPolicy::kCrlOptional.
  // CRLPolicy::kCrlRequiredWithFallback is not yet supported (tracked under
  // crbug.com/40118254) and triggers an OSP_CHECK failure if passed.
  void set_crl_policy(CRLPolicy policy);
  CRLPolicy crl_policy() const { return crl_policy_; }

  // Configures the overall timeout covering both TLS connection establishment
  // and Cast device authentication for subsequent Connect() calls. A zero
  // duration disables the timeout (default).
  void set_connect_timeout(Clock::duration timeout);
  Clock::duration connect_timeout() const { return connect_timeout_; }

  // Begins connecting to a Cast device at `endpoint`.  If a successful
  // connection is made, including device authentication, the new CastSocket
  // will be passed to `client_`'s OnConnected method.  The new CastSocket will
  // have its client set to `client`.  If any part of the connection process
  // fails, `client_`'s OnError method is called instead.  This includes if the
  // device's media policy, as determined by authentication, is audio-only and
  // `media_policy` is kIncludesVideo.
  void Connect(const IPEndpoint& endpoint,
               DeviceMediaPolicy media_policy,
               CastSocket::Client* client);

  // TlsConnectionFactory::Client overrides.
  void OnAccepted(TlsConnectionFactory* factory,
                  std::vector<uint8_t> der_x509_peer_cert,
                  std::unique_ptr<TlsConnection> connection) override;
  void OnConnected(TlsConnectionFactory* factory,
                   std::vector<uint8_t> der_x509_peer_cert,
                   std::unique_ptr<TlsConnection> connection) override;
  void OnConnectionFailed(TlsConnectionFactory* factory,
                          const IPEndpoint& remote_address) override;
  void OnError(TlsConnectionFactory* factory, const Error& error) override;

 private:
  struct PendingConnection {
    IPEndpoint endpoint;
    DeviceMediaPolicy media_policy;
    raw_ptr<CastSocket::Client> client;
    std::unique_ptr<Alarm> timeout_alarm;
    Clock::time_point deadline = Clock::time_point::max();
  };

  struct PendingAuth {
    IPEndpoint endpoint;
    DeviceMediaPolicy media_policy;
    std::unique_ptr<CastSocket, TaskRunnerDeleter> socket;
    raw_ptr<CastSocket::Client> client;
    std::unique_ptr<AuthContext> auth_context;
    std::unique_ptr<ParsedCertificate> peer_cert;
    std::unique_ptr<Alarm> timeout_alarm;
  };

  friend bool operator<(const std::unique_ptr<PendingAuth>& a, int b);
  friend bool operator<(int a, const std::unique_ptr<PendingAuth>& b);

  std::vector<PendingConnection>::iterator FindPendingConnection(
      const IPEndpoint& endpoint);
  bool ConsumeTimedOutConnection(const IPEndpoint& endpoint);
  void OnConnectTimeout(const IPEndpoint& endpoint);
  void OnAuthTimeout(int socket_id);

  // CastSocket::Client overrides.
  void OnError(CastSocket* socket, const Error& error) override;
  void OnMessage(CastSocket* socket, proto::CastMessage message) override;

  const raw_ref<Client> client_;
  const raw_ref<TaskRunner> task_runner_;
  const ClockNowFunctionPtr now_function_;
  raw_ptr<TlsConnectionFactory> factory_ = nullptr;
  std::vector<PendingConnection> pending_connections_;
  // Tracks timed-out in-flight TlsConnectionFactory::Connect() attempts per
  // endpoint so late OnConnectionFailed()/OnConnected() callbacks are
  // absorbed instead of colliding with subsequent retries.
  // TODO(crbug.com/40118254): Replace this with per-attempt cancellation on
  // TlsConnectionFactory.
  FlatMap<IPEndpoint, size_t> timed_out_connections_;
  std::vector<std::unique_ptr<PendingAuth>> pending_auth_;

  CRLPolicy crl_policy_ = CRLPolicy::kCrlOptional;
  Clock::duration connect_timeout_ = Clock::duration::zero();

  // Trust stores for use with AuthenticateChallengeReply.
  std::unique_ptr<TrustStore> cast_trust_store_;
  std::unique_ptr<TrustStore> crl_trust_store_;
};

}  // namespace openscreen::cast

#endif  // CAST_SENDER_PUBLIC_SENDER_SOCKET_FACTORY_H_
