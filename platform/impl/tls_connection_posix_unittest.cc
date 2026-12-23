// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "platform/impl/tls_connection_posix.h"

#include <fcntl.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/api/time.h"
#include "platform/base/error.h"
#include "platform/base/ip_address.h"
#include "platform/impl/socket_address_posix.h"
#include "platform/impl/stream_socket_posix.h"
#include "platform/impl/task_runner.h"
#include "platform/impl/tls_write_buffer.h"
#include "platform/test/fake_clock.h"
#include "platform/test/fake_task_runner.h"
#include "testing/util/task_util.h"
#include "util/crypto/certificate_utils.h"
#include "util/crypto/openssl_util.h"

namespace openscreen {
namespace {

using ::testing::_;

constexpr auto kTestTimeout = std::chrono::seconds(10);

class ScopedFd {
 public:
  ScopedFd() = default;
  explicit ScopedFd(int fd) : fd_(fd) {}
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  ScopedFd(ScopedFd&& other) noexcept : fd_(other.release()) {}
  ScopedFd& operator=(ScopedFd&& other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }
  ~ScopedFd() { reset(); }

  int get() const { return fd_; }

  int release() {
    const int fd = fd_;
    fd_ = -1;
    return fd;
  }

  void reset(int fd = -1) {
    if (fd_ >= 0) {
      close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_ = -1;
};

class TestTlsConnection final : public TlsConnectionPosix {
 public:
  TestTlsConnection(std::unique_ptr<StreamSocket> socket,
                    TaskRunner& task_runner,
                    bssl::UniquePtr<SSL> ssl)
      : TlsConnectionPosix(std::move(socket), task_runner, std::move(ssl)) {}
};

class MockTlsConnectionClient : public TlsConnection::Client {
 public:
  MOCK_METHOD(void,
              OnError,
              (Connection * connection, const Error& error),
              (override));
  MOCK_METHOD(void,
              OnRead,
              (Connection * connection, std::vector<uint8_t> block),
              (override));
  MOCK_METHOD(void, OnWriteReady, (Connection * connection), (override));
};

bool SetNonBlocking(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags == -1) {
    return false;
  }
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1;
}

struct ConnectedTlsPair {
  // Declare server_fd before server_ssl so server_ssl shuts down cleanly
  // before closing the underlying descriptor.
  ScopedFd server_fd;
  bssl::UniquePtr<SSL_CTX> server_ctx;
  bssl::UniquePtr<SSL_CTX> client_ctx;
  bssl::UniquePtr<SSL> server_ssl;
  bssl::UniquePtr<SSL> client_ssl;
  std::unique_ptr<StreamSocketPosix> client_socket;
};

ConnectedTlsPair CreateConnectedTlsPair() {
  EnsureOpenSSLInit();
  ConnectedTlsPair pair;

  bssl::UniquePtr<EVP_PKEY> key = GenerateRsaKeyPair(2048);
  EXPECT_TRUE(key);
  ErrorOr<bssl::UniquePtr<X509>> cert = CreateSelfSignedX509Certificate(
      "localhost", std::chrono::hours(24), *key);
  EXPECT_TRUE(cert);

  pair.server_ctx.reset(SSL_CTX_new(TLS_method()));
  EXPECT_TRUE(pair.server_ctx);
  EXPECT_EQ(SSL_CTX_use_certificate(pair.server_ctx.get(), cert.value().get()),
            1);
  EXPECT_EQ(SSL_CTX_use_PrivateKey(pair.server_ctx.get(), key.get()), 1);

  pair.client_ctx.reset(SSL_CTX_new(TLS_method()));
  EXPECT_TRUE(pair.client_ctx);
  SSL_CTX_set_mode(pair.client_ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE);

  int fds[2] = {-1, -1};
  EXPECT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  ScopedFd client_fd(fds[0]);
  pair.server_fd.reset(fds[1]);
  EXPECT_TRUE(SetNonBlocking(client_fd.get()));
  EXPECT_TRUE(SetNonBlocking(pair.server_fd.get()));

  // macOS AF_UNIX stream sockets default to 8 KiB, smaller than a single 16 KiB
  // TLS record. Request larger buffers so single-step writes can progress.
  constexpr int kSocketBufferBytes = 64 * 1024;
  for (int fd : {client_fd.get(), pair.server_fd.get()}) {
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &kSocketBufferBytes,
               sizeof(kSocketBufferBytes));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &kSocketBufferBytes,
               sizeof(kSocketBufferBytes));
  }

  pair.server_ssl.reset(SSL_new(pair.server_ctx.get()));
  pair.client_ssl.reset(SSL_new(pair.client_ctx.get()));
  EXPECT_TRUE(pair.server_ssl);
  EXPECT_TRUE(pair.client_ssl);
  SSL_set_verify(pair.client_ssl.get(), SSL_VERIFY_NONE, nullptr);

  EXPECT_EQ(SSL_set_fd(pair.server_ssl.get(), pair.server_fd.get()), 1);
  EXPECT_EQ(SSL_set_fd(pair.client_ssl.get(), client_fd.get()), 1);

  bool client_done = false;
  bool server_done = false;
  const auto deadline = std::chrono::steady_clock::now() + kTestTimeout;
  while ((!client_done || !server_done) &&
         std::chrono::steady_clock::now() < deadline) {
    if (!client_done) {
      const int rc = SSL_connect(pair.client_ssl.get());
      if (rc == 1) {
        client_done = true;
      } else {
        const int err = SSL_get_error(pair.client_ssl.get(), rc);
        EXPECT_TRUE(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
            << "SSL_connect error: " << err;
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
          break;
        }
      }
    }
    if (!server_done) {
      const int rc = SSL_accept(pair.server_ssl.get());
      if (rc == 1) {
        server_done = true;
      } else {
        const int err = SSL_get_error(pair.server_ssl.get(), rc);
        EXPECT_TRUE(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
            << "SSL_accept error: " << err;
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
          break;
        }
      }
    }
  }
  EXPECT_TRUE(client_done);
  EXPECT_TRUE(server_done);

  const IPEndpoint kLoopbackEndpoint{IPAddress::kV4LoopbackAddress(), 12345};
  pair.client_socket = std::make_unique<StreamSocketPosix>(
      SocketAddressPosix(kLoopbackEndpoint), kLoopbackEndpoint,
      client_fd.release());
  return pair;
}

void DrainNonBlockingSsl(SSL* ssl) {
  std::vector<uint8_t> scratch(16384);
  for (;;) {
    const int n = SSL_read(ssl, scratch.data(), scratch.size());
    if (n <= 0) {
      const int err = SSL_get_error(ssl, n);
      EXPECT_TRUE(err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE);
      break;
    }
  }
}

TEST(TlsConnectionPosixTest, BufferSaturationAndConsumeTriggerOnWriteReady) {
  ConnectedTlsPair pair = CreateConnectedTlsPair();
  ASSERT_FALSE(::testing::Test::HasFailure());

  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<MockTlsConnectionClient> client;

  TestTlsConnection connection(std::move(pair.client_socket), task_runner,
                               std::move(pair.client_ssl));
  connection.SetClient(&client);

  constexpr size_t kHalfBufferSize = TlsWriteBuffer::kBufferSizeBytes / 2;
  std::vector<uint8_t> half_chunk(kHalfBufferSize, 0xAB);
  EXPECT_TRUE(connection.Send(half_chunk));
  EXPECT_TRUE(connection.HasPendingWrite());
  EXPECT_TRUE(connection.Send(half_chunk));

  // Buffer is now full; the next Send() must return false and arm
  // write_blocked_ without triggering OnWriteReady() yet.
  const uint8_t kSingleByte = 0x42;
  EXPECT_FALSE(connection.Send(ByteView(&kSingleByte, 1)));
  task_runner.RunTasksUntilIdle();

  // Draining any portion via SendAvailableBytes() calls Consume() and schedules
  // a single OnWriteReady() notification. Pump alongside peer reads so
  // platforms with small AF_UNIX buffers can still complete a full TLS record.
  bool write_ready_notified = false;
  EXPECT_CALL(client, OnWriteReady(&connection))
      .Times(1)
      .WillOnce([&write_ready_notified](Connection*) {
        write_ready_notified = true;
      });
  for (int attempt = 0; attempt < 32 && !write_ready_notified; ++attempt) {
    connection.SendAvailableBytes();
    DrainNonBlockingSsl(pair.server_ssl.get());
    task_runner.RunTasksUntilIdle();
  }
  EXPECT_TRUE(write_ready_notified);
  testing::Mock::VerifyAndClearExpectations(&client);

  // Space freed by Consume() allows new bytes to be pushed.
  EXPECT_TRUE(connection.Send(ByteView(&kSingleByte, 1)));

  // Subsequent drains when not write-blocked must not spuriously notify
  // OnWriteReady().
  EXPECT_CALL(client, OnWriteReady(_)).Times(0);
  for (int attempt = 0; attempt < 4; ++attempt) {
    DrainNonBlockingSsl(pair.server_ssl.get());
    connection.SendAvailableBytes();
    task_runner.RunTasksUntilIdle();
  }

  connection.SetClient(nullptr);
}

TEST(TlsConnectionPosixTest, CrossThreadSaturationAndConsumeWakesProducer) {
  ConnectedTlsPair pair = CreateConnectedTlsPair();
  ASSERT_FALSE(::testing::Test::HasFailure());

  constexpr size_t kChunkSize = 32 * 1024;
  constexpr size_t kTotalChunks = 96;  // 3 MiB = 6x TlsWriteBuffer capacity.
  constexpr size_t kTotalBytes = kChunkSize * kTotalChunks;

  class CrossThreadProducerClient final : public TlsConnection::Client {
   public:
    CrossThreadProducerClient(size_t chunk_size, size_t total_chunks)
        : chunk_size_(chunk_size),
          total_chunks_(total_chunks),
          chunk_(chunk_size) {}

    void set_connection(TlsConnection* connection) { connection_ = connection; }

    void Pump() {
      while (next_chunk_ < total_chunks_) {
        std::fill(chunk_.begin(), chunk_.end(),
                  ExpectedByte(next_chunk_ * chunk_size_));
        if (!connection_->Send(chunk_)) {
          blocked_count_.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        ++next_chunk_;
      }
      if (!signaled_) {
        signaled_ = true;
        all_sent_promise_.set_value();
      }
    }

    void OnError(Connection*, const Error&) override {
      error_occurred_.store(true, std::memory_order_release);
      if (!signaled_) {
        signaled_ = true;
        all_sent_promise_.set_value();
      }
    }

    void OnRead(Connection*, std::vector<uint8_t>) override {}

    void OnWriteReady(Connection*) override {
      write_ready_count_.fetch_add(1, std::memory_order_relaxed);
      Pump();
    }

    std::future<void> GetAllSentFuture() {
      return all_sent_promise_.get_future();
    }

    int blocked_count() const {
      return blocked_count_.load(std::memory_order_relaxed);
    }
    int write_ready_count() const {
      return write_ready_count_.load(std::memory_order_relaxed);
    }
    bool error_occurred() const {
      return error_occurred_.load(std::memory_order_acquire);
    }

    static uint8_t ExpectedByte(size_t offset) {
      const size_t chunk_idx = offset / kChunkSize;
      return static_cast<uint8_t>((chunk_idx * 31 + 7) & 0xFF);
    }

   private:
    const size_t chunk_size_;
    const size_t total_chunks_;
    std::vector<uint8_t> chunk_;
    TlsConnection* connection_ = nullptr;
    size_t next_chunk_ = 0;
    bool signaled_ = false;
    std::promise<void> all_sent_promise_;
    std::atomic<int> blocked_count_{0};
    std::atomic<int> write_ready_count_{0};
    std::atomic<bool> error_occurred_{false};
  };

  TaskRunnerImpl task_runner(&Clock::now);
  std::thread producer_thread(
      [&task_runner]() { task_runner.RunUntilStopped(); });

  CrossThreadProducerClient producer_client(kChunkSize, kTotalChunks);
  std::unique_ptr<TestTlsConnection> connection;
  std::future<void> all_sent_future = producer_client.GetAllSentFuture();

  RunOnTaskRunner(task_runner, [&]() {
    connection = std::make_unique<TestTlsConnection>(
        std::move(pair.client_socket), task_runner, std::move(pair.client_ssl));
    producer_client.set_connection(connection.get());
    connection->SetClient(&producer_client);
    // Saturate the 512 KiB buffer on the producer thread before starting the
    // consumer so write_blocked_ is deterministically exercised.
    producer_client.Pump();
  });

  std::atomic<bool> stop_consumer{false};
  std::atomic<size_t> received_bytes{0};
  std::atomic<bool> data_mismatch{false};
  std::atomic<int> consumer_ssl_error{SSL_ERROR_NONE};

  std::thread consumer_thread([&]() {
    std::vector<uint8_t> read_buf(32768);
    size_t local_received = 0;
    const auto deadline = std::chrono::steady_clock::now() + kTestTimeout;
    while (!stop_consumer.load(std::memory_order_acquire) &&
           local_received < kTotalBytes &&
           std::chrono::steady_clock::now() < deadline) {
      connection->SendAvailableBytes();

      bool made_progress = false;
      for (;;) {
        const int n =
            SSL_read(pair.server_ssl.get(), read_buf.data(), read_buf.size());
        if (n > 0) {
          made_progress = true;
          for (int i = 0; i < n; ++i) {
            if (read_buf[i] !=
                CrossThreadProducerClient::ExpectedByte(local_received + i)) {
              data_mismatch.store(true, std::memory_order_release);
            }
          }
          local_received += static_cast<size_t>(n);
          continue;
        }
        const int err = SSL_get_error(pair.server_ssl.get(), n);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
          break;
        }
        consumer_ssl_error.store(err, std::memory_order_release);
        break;
      }

      if (consumer_ssl_error.load(std::memory_order_acquire) !=
              SSL_ERROR_NONE ||
          data_mismatch.load(std::memory_order_acquire)) {
        break;
      }

      if (!made_progress && !connection->HasPendingWrite()) {
        struct pollfd pfd{
            .fd = pair.server_fd.get(), .events = POLLIN, .revents = 0};
        poll(&pfd, 1, 1);
      }
    }
    received_bytes.store(local_received, std::memory_order_release);
  });

  const std::future_status send_status = all_sent_future.wait_for(kTestTimeout);
  if (send_status != std::future_status::ready) {
    stop_consumer.store(true, std::memory_order_release);
  }

  consumer_thread.join();
  RunOnTaskRunner(task_runner, [&]() {
    if (connection) {
      connection->SetClient(nullptr);
      connection.reset();
    }
  });
  task_runner.RequestStopSoon();
  producer_thread.join();

  EXPECT_EQ(send_status, std::future_status::ready);
  EXPECT_FALSE(producer_client.error_occurred());
  EXPECT_EQ(consumer_ssl_error.load(), SSL_ERROR_NONE);
  EXPECT_FALSE(data_mismatch.load());
  EXPECT_GE(producer_client.blocked_count(), 1);
  EXPECT_GE(producer_client.write_ready_count(), 1);
  EXPECT_EQ(received_bytes.load(), kTotalBytes);
}

}  // namespace
}  // namespace openscreen
