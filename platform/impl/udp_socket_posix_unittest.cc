// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "platform/impl/udp_socket_posix.h"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <stdint.h>
#include <sys/socket.h>

#include <array>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "build/build_config.h"
#if ENABLE_UDP_GSO
#include <netinet/udp.h>
#endif  // ENABLE_UDP_GSO
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/api/task_runner.h"
#include "platform/api/time.h"
#include "platform/base/byte_span.h"
#include "platform/base/error.h"
#include "platform/test/fake_clock.h"
#include "platform/test/fake_task_runner.h"
#include "platform/test/fake_udp_socket.h"

namespace openscreen {
namespace {

using testing::_;

TEST(UdpSocketPosixTest, SetsBufferSizes) {
  const uint8_t kIpV4AddrAny[4] = {};
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<FakeUdpSocket::MockClient> client;
  ErrorOr<std::unique_ptr<UdpSocket>> create_result = UdpSocket::Create(
      task_runner, &client, IPEndpoint{IPAddress(kIpV4AddrAny), 0});
  ASSERT_TRUE(create_result) << create_result.error();
  const auto socket = std::move(create_result.value());
  EXPECT_CALL(client, OnBound(_)).Times(1);
  socket->Bind();

  constexpr size_t kTestReceiveBufferSize = 10000;
  constexpr size_t kTestSendBufferSize = 20000;
  socket->SetReceiveBufferSize(kTestReceiveBufferSize);
  socket->SetSendBufferSize(kTestSendBufferSize);

  int rcvbuf = 0;
  socklen_t optlen = sizeof(rcvbuf);
  int res =
      getsockopt(static_cast<UdpSocketPosix*>(socket.get())->GetHandle().fd,
                 SOL_SOCKET, SO_RCVBUF, &rcvbuf, &optlen);
  ASSERT_EQ(res, 0);
  // Linux kernel doubles the requested buffer size for bookkeeping, or sets
  // it to at least the requested value.
  EXPECT_GE(static_cast<size_t>(rcvbuf), kTestReceiveBufferSize);

  int sndbuf = 0;
  optlen = sizeof(sndbuf);
  res = getsockopt(static_cast<UdpSocketPosix*>(socket.get())->GetHandle().fd,
                   SOL_SOCKET, SO_SNDBUF, &sndbuf, &optlen);
  ASSERT_EQ(res, 0);
  EXPECT_GE(static_cast<size_t>(sndbuf), kTestSendBufferSize);
}

// Tests that binding to an ephemeral port resolves the OS-assigned port, and
// that the socket's IP version is unaffected by resolving the local endpoint.
TEST(UdpSocketPosixTest, BindResolvesEphemeralPort) {
  const uint8_t kIpV4Loopback[4] = {127, 0, 0, 1};
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<FakeUdpSocket::MockClient> client;
  ErrorOr<std::unique_ptr<UdpSocket>> create_result = UdpSocket::Create(
      task_runner, &client, IPEndpoint{IPAddress(kIpV4Loopback), 0});
  ASSERT_TRUE(create_result) << create_result.error();
  const auto socket = std::move(create_result.value());
  ASSERT_TRUE(socket->IsIPv4());

  IPEndpoint endpoint_when_bound;
  EXPECT_CALL(client, OnBound(socket.get())).WillOnce([&](UdpSocket* s) {
    endpoint_when_bound = s->GetLocalEndpoint();
  });
  socket->Bind();

  EXPECT_NE(0, endpoint_when_bound.port);
  EXPECT_EQ(IPAddress(kIpV4Loopback), endpoint_when_bound.address);
  EXPECT_EQ(endpoint_when_bound, socket->GetLocalEndpoint());
  EXPECT_TRUE(socket->IsIPv4());
  EXPECT_FALSE(socket->IsIPv6());
}

// Creates a UDP socket for `endpoint` that reports to `client`.
std::unique_ptr<UdpSocket> CreateSocket(TaskRunner& task_runner,
                                        UdpSocket::Client& client,
                                        const IPEndpoint& endpoint) {
  ErrorOr<std::unique_ptr<UdpSocket>> result =
      UdpSocket::Create(task_runner, &client, endpoint);
  EXPECT_TRUE(result) << result.error();
  return result ? std::move(result.value()) : nullptr;
}

int GetSocketOption(const UdpSocket& socket, int option) {
  int value = -1;
  socklen_t optlen = sizeof(value);
  const int res =
      getsockopt(static_cast<const UdpSocketPosix&>(socket).GetHandle().fd,
                 SOL_SOCKET, option, &value, &optlen);
  EXPECT_EQ(res, 0);
  return value;
}

TEST(UdpSocketPosixTest, DoesNotSetReuseAddressByDefault) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<FakeUdpSocket::MockClient> client;
  const auto socket = CreateSocket(
      task_runner, client, IPEndpoint{IPAddress::kV4LoopbackAddress(), 0});
  ASSERT_TRUE(socket);
  EXPECT_CALL(client, OnBound(_)).Times(1);
  socket->Bind();

  EXPECT_EQ(GetSocketOption(*socket, SO_REUSEADDR), 0);
#if BUILDFLAG(IS_APPLE)
  EXPECT_EQ(GetSocketOption(*socket, SO_REUSEPORT), 0);
#endif  // BUILDFLAG(IS_APPLE)
}

TEST(UdpSocketPosixTest, SetsReuseAddressWhenEnabled) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<FakeUdpSocket::MockClient> client;
  const auto socket = CreateSocket(
      task_runner, client, IPEndpoint{IPAddress::kV4LoopbackAddress(), 0});
  ASSERT_TRUE(socket);
  socket->SetReuseAddress(true);
  EXPECT_CALL(client, OnBound(_)).Times(1);
  socket->Bind();

  EXPECT_NE(GetSocketOption(*socket, SO_REUSEADDR), 0);
#if BUILDFLAG(IS_APPLE)
  EXPECT_NE(GetSocketOption(*socket, SO_REUSEPORT), 0);
#endif  // BUILDFLAG(IS_APPLE)
}

// When address reuse is enabled on both sockets, they can bind the same port,
// as required by mDNS.
TEST(UdpSocketPosixTest, ReusableSocketsCanSharePort) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);

  testing::StrictMock<FakeUdpSocket::MockClient> first_client;
  const auto first_socket =
      CreateSocket(task_runner, first_client,
                   IPEndpoint{IPAddress::kV4LoopbackAddress(), 0});
  ASSERT_TRUE(first_socket);
  first_socket->SetReuseAddress(true);
  EXPECT_CALL(first_client, OnBound(_)).Times(1);
  first_socket->Bind();
  const IPEndpoint bound_endpoint = first_socket->GetLocalEndpoint();
  ASSERT_NE(bound_endpoint.port, 0);

  testing::StrictMock<FakeUdpSocket::MockClient> second_client;
  const auto second_socket =
      CreateSocket(task_runner, second_client, bound_endpoint);
  ASSERT_TRUE(second_socket);
  second_socket->SetReuseAddress(true);
  EXPECT_CALL(second_client, OnBound(_)).Times(1);
  second_socket->Bind();
}

// When address reuse is disabled, the port assigned by the OS must not be
// shareable with another socket, even one that requests address reuse.
TEST(UdpSocketPosixTest, NonReusableSocketPortCannotBeShared) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);

  testing::StrictMock<FakeUdpSocket::MockClient> first_client;
  const auto first_socket =
      CreateSocket(task_runner, first_client,
                   IPEndpoint{IPAddress::kV4LoopbackAddress(), 0});
  ASSERT_TRUE(first_socket);
  EXPECT_CALL(first_client, OnBound(_)).Times(1);
  first_socket->Bind();
  const IPEndpoint bound_endpoint = first_socket->GetLocalEndpoint();
  ASSERT_NE(bound_endpoint.port, 0);

  testing::StrictMock<FakeUdpSocket::MockClient> second_client;
  const auto second_socket =
      CreateSocket(task_runner, second_client, bound_endpoint);
  ASSERT_TRUE(second_socket);
  second_socket->SetReuseAddress(true);
  EXPECT_CALL(second_client, OnError(_, _)).Times(1);
  second_socket->Bind();
}

TEST(UdpSocketPosixTest, SetsDscp) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<FakeUdpSocket::MockClient> client;
  const auto socket = CreateSocket(
      task_runner, client, IPEndpoint{IPAddress::kV4LoopbackAddress(), 0});
  ASSERT_TRUE(socket);
  EXPECT_CALL(client, OnBound(_)).Times(1);
  socket->Bind();

  socket->SetDscp(UdpSocket::DscpMode::kAF41);

  int tos = -1;
  socklen_t optlen = sizeof(tos);
  ASSERT_EQ(getsockopt(static_cast<UdpSocketPosix&>(*socket).GetHandle().fd,
                       IPPROTO_IP, IP_TOS, &tos, &optlen),
            0);
  // DSCP occupies the six most significant bits of the TOS byte.
  EXPECT_EQ(tos >> 2, static_cast<int>(UdpSocket::DscpMode::kAF41));
}

// DSCP is only a QoS hint, so failing to set it must not close the socket or
// report a fatal error to the client.
TEST(UdpSocketPosixTest, SetDscpFailureKeepsSocketOpen) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<FakeUdpSocket::MockClient> client;

  // setsockopt() fails with ENOTSOCK on a file descriptor that is not a
  // socket. No PlatformClientPosix is passed, so no reader polls `fd`.
  const int fd = open("/dev/null", O_RDONLY);
  ASSERT_GE(fd, 0);
  UdpSocketPosix socket(task_runner, &client, SocketHandle(fd),
                        IPEndpoint{IPAddress::kV4LoopbackAddress(), 0},
                        /*platform_client=*/nullptr);

  EXPECT_CALL(client, OnError(_, _)).Times(0);
  socket.SetDscp(UdpSocket::DscpMode::kEF);
  EXPECT_EQ(socket.GetHandle().fd, fd);
}

std::vector<uint8_t> ReceiveLoopbackPacket(const UdpSocket& receiver,
                                           int timeout_ms = 1000) {
  const int fd = static_cast<const UdpSocketPosix&>(receiver).GetHandle().fd;
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int poll_result = poll(&pfd, 1, timeout_ms);
  EXPECT_EQ(poll_result, 1);
  if (poll_result != 1) {
    return {};
  }

  std::vector<uint8_t> buffer(4096);
  const ssize_t bytes_read = recv(fd, buffer.data(), buffer.size(), 0);
  EXPECT_GE(bytes_read, 0);
  if (bytes_read < 0) {
    return {};
  }
  buffer.resize(static_cast<size_t>(bytes_read));
  return buffer;
}

struct LoopbackPair {
  FakeClock clock{Clock::now()};
  FakeTaskRunner task_runner{clock};
  testing::StrictMock<FakeUdpSocket::MockClient> sender_client;
  testing::StrictMock<FakeUdpSocket::MockClient> receiver_client;
  std::unique_ptr<UdpSocket> sender;
  std::unique_ptr<UdpSocket> receiver;

  void Init() {
    sender = CreateSocket(task_runner, sender_client,
                          IPEndpoint{IPAddress::kV4LoopbackAddress(), 0});
    receiver = CreateSocket(task_runner, receiver_client,
                            IPEndpoint{IPAddress::kV4LoopbackAddress(), 0});
    ASSERT_TRUE(sender);
    ASSERT_TRUE(receiver);
    EXPECT_CALL(sender_client, OnBound(_)).Times(1);
    EXPECT_CALL(receiver_client, OnBound(_)).Times(1);
    sender->Bind();
    receiver->Bind();
  }
};

std::vector<ByteView> MakeViews(
    const std::vector<std::vector<uint8_t>>& packets) {
  std::vector<ByteView> views;
  views.reserve(packets.size());
  for (const auto& pkt : packets) {
    views.emplace_back(pkt);
  }
  return views;
}

std::vector<ByteView> MakeViews(const std::vector<std::string>& payloads) {
  std::vector<ByteView> views;
  views.reserve(payloads.size());
  for (const std::string& p : payloads) {
    views.push_back(ByteViewFromString(p));
  }
  return views;
}

#if ENABLE_UDP_GSO
bool KernelSupportsUdpGso(const UdpSocket& socket) {
#ifndef SOL_UDP
#define SOL_UDP 17
#endif  // !defined(SOL_UDP)
#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif  // !defined(UDP_SEGMENT)
  int gso_size = 0;
  socklen_t optlen = sizeof(gso_size);
  const int fd = static_cast<const UdpSocketPosix&>(socket).GetHandle().fd;
  return getsockopt(fd, SOL_UDP, UDP_SEGMENT, &gso_size, &optlen) == 0;
}
#endif  // ENABLE_UDP_GSO

TEST(UdpSocketPosixTest, SendMessagesEmptyIsNoOp) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<FakeUdpSocket::MockClient> client;
  const auto socket = CreateSocket(
      task_runner, client, IPEndpoint{IPAddress::kV4LoopbackAddress(), 0});
  ASSERT_TRUE(socket);
  EXPECT_CALL(client, OnBound(_)).Times(1);
  socket->Bind();

  EXPECT_CALL(client, OnSendError(_, _)).Times(0);
  socket->SendMessages({}, IPEndpoint{IPAddress::kV4LoopbackAddress(), 12345});
}

TEST(UdpSocketPosixTest, SendMessagesSinglePacketDeliversToLoopback) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());

  const std::string payload = "single-packet";
  const std::array<ByteView, 1> messages = {ByteViewFromString(payload)};
  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(messages, pair.receiver->GetLocalEndpoint());

  const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
  EXPECT_EQ(ByteViewToString(received), payload);
}

TEST(UdpSocketPosixTest, SendMessagesMultiplePacketsDeliversAllInOrder) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());

  const std::vector<std::string> payloads = {"pkt-0", "pkt-1", "pkt-22",
                                             "pkt-333", "pkt-4444"};
  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(MakeViews(payloads),
                            pair.receiver->GetLocalEndpoint());

  for (const std::string& expected : payloads) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(ByteViewToString(received), expected);
  }
}

TEST(UdpSocketPosixTest, SendMessagesMultiChunkMmsgDeliversAllPackets) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());
  pair.receiver->SetReceiveBufferSize(256 * 1024);

  // Strictly increasing sizes bypass GSO so SendMessagesMmsg()'s 64-message
  // chunking loop is exercised.
  constexpr size_t kNumPackets = 70;
  std::vector<std::vector<uint8_t>> packets(kNumPackets);
  for (size_t i = 0; i < kNumPackets; ++i) {
    packets[i].assign(64 + i, static_cast<uint8_t>(i));
    packets[i][0] = static_cast<uint8_t>(i & 0xff);
    packets[i][1] = static_cast<uint8_t>((i + 1) & 0xff);
  }

  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(MakeViews(packets),
                            pair.receiver->GetLocalEndpoint());

  for (size_t i = 0; i < kNumPackets; ++i) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(received, packets[i]) << "Mismatch at packet " << i;
  }
}

TEST(UdpSocketPosixTest, SendMessagesOnClosedSocketCallsOnSendError) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::StrictMock<FakeUdpSocket::MockClient> client;

  UdpSocketPosix socket(task_runner, &client, SocketHandle(-1),
                        IPEndpoint{IPAddress::kV4LoopbackAddress(), 0},
                        /*platform_client=*/nullptr);

  const std::array<ByteView, 2> messages = {ByteViewFromString("one"),
                                            ByteViewFromString("two")};
  EXPECT_CALL(client, OnSendError(&socket, _))
      .WillOnce([](UdpSocket*, const Error& error) {
        EXPECT_EQ(error.code(), Error::Code::kSocketClosedFailure);
      });
  socket.SendMessages(messages,
                      IPEndpoint{IPAddress::kV4LoopbackAddress(), 12345});
}

TEST(UdpSocketPosixTest, SendMessagesWithNullClientOnClosedSocketDoesNotCrash) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);

  UdpSocketPosix socket(task_runner, /*client=*/nullptr, SocketHandle(-1),
                        IPEndpoint{IPAddress::kV4LoopbackAddress(), 0},
                        /*platform_client=*/nullptr);

  const std::array<ByteView, 2> messages = {ByteViewFromString("one"),
                                            ByteViewFromString("two")};
  const IPEndpoint dest{IPAddress::kV4LoopbackAddress(), 12345};
  socket.SendMessages(std::span<const ByteView>(messages).subspan(0, 1), dest);
  socket.SendMessages(messages, dest);
}

TEST(UdpSocketPosixTest, SendMessagesIpv6LoopbackDeliversAllInOrder) {
  FakeClock clock(Clock::now());
  FakeTaskRunner task_runner(clock);
  testing::NiceMock<FakeUdpSocket::MockClient> sender_client;
  testing::NiceMock<FakeUdpSocket::MockClient> receiver_client;

  ErrorOr<std::unique_ptr<UdpSocket>> sender_result =
      UdpSocket::Create(task_runner, &sender_client,
                        IPEndpoint{IPAddress::kV6LoopbackAddress(), 0});
  ErrorOr<std::unique_ptr<UdpSocket>> receiver_result =
      UdpSocket::Create(task_runner, &receiver_client,
                        IPEndpoint{IPAddress::kV6LoopbackAddress(), 0});
  if (!sender_result || !receiver_result) {
    GTEST_SKIP() << "IPv6 UDP socket creation unavailable in test environment";
  }

  std::unique_ptr<UdpSocket> sender = std::move(sender_result.value());
  std::unique_ptr<UdpSocket> receiver = std::move(receiver_result.value());

  bool sender_bound = false;
  bool receiver_bound = false;
  ON_CALL(sender_client, OnBound(_)).WillByDefault([&](UdpSocket*) {
    sender_bound = true;
  });
  ON_CALL(receiver_client, OnBound(_)).WillByDefault([&](UdpSocket*) {
    receiver_bound = true;
  });
  sender->Bind();
  receiver->Bind();
  if (!sender_bound || !receiver_bound) {
    GTEST_SKIP() << "IPv6 loopback bind unavailable in test environment";
  }

  const std::vector<std::string> payloads = {"v6-0", "v6-1", "v6-22"};
  EXPECT_CALL(sender_client, OnSendError(_, _)).Times(0);
  sender->SendMessages(MakeViews(payloads), receiver->GetLocalEndpoint());

  for (const std::string& expected : payloads) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*receiver);
    EXPECT_EQ(ByteViewToString(received), expected);
  }
}

TEST(UdpSocketPosixTest, SendMessagesGsoUniformAndShorterTail) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());

  std::vector<std::vector<uint8_t>> packets(5);
  for (size_t i = 0; i < 4; ++i) {
    packets[i].assign(1200, static_cast<uint8_t>(0x10 + i));
    packets[i][0] = static_cast<uint8_t>(i);
  }
  packets[4].assign(350, 0x99);
  packets[4][0] = 4;

  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(MakeViews(packets),
                            pair.receiver->GetLocalEndpoint());

#if ENABLE_UDP_GSO
  if (KernelSupportsUdpGso(*pair.sender)) {
    EXPECT_TRUE(static_cast<UdpSocketPosix&>(*pair.sender)
                    .is_gso_supported_for_testing());
  }
#endif  // ENABLE_UDP_GSO

  for (size_t i = 0; i < packets.size(); ++i) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(received, packets[i]) << "Mismatch at packet " << i;
  }
}

TEST(UdpSocketPosixTest, SendMessagesGsoMixedLeadingRtcpAndVideoBurst) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());

  std::vector<std::vector<uint8_t>> packets(5);
  packets[0].assign(72, 0xa0);
  packets[1].assign(1200, 0xb1);
  packets[2].assign(1200, 0xb2);
  packets[3].assign(1200, 0xb3);
  packets[4].assign(350, 0xc4);

  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(MakeViews(packets),
                            pair.receiver->GetLocalEndpoint());

#if ENABLE_UDP_GSO
  if (KernelSupportsUdpGso(*pair.sender)) {
    EXPECT_TRUE(static_cast<UdpSocketPosix&>(*pair.sender)
                    .is_gso_supported_for_testing());
  }
#endif  // ENABLE_UDP_GSO

  for (size_t i = 0; i < packets.size(); ++i) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(received, packets[i]) << "Mismatch at packet " << i;
  }
}

TEST(UdpSocketPosixTest, SendMessagesGsoExceedsMaxBytesSplitsCleanly) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());
  pair.receiver->SetReceiveBufferSize(256 * 1024);

  constexpr size_t kNumPackets = 60;
  std::vector<std::vector<uint8_t>> packets(kNumPackets);
  for (size_t i = 0; i < kNumPackets; ++i) {
    packets[i].assign(1200, static_cast<uint8_t>(i & 0xff));
    packets[i][0] = static_cast<uint8_t>(i & 0xff);
    packets[i][1] = static_cast<uint8_t>((i >> 8) & 0xff);
  }

  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(MakeViews(packets),
                            pair.receiver->GetLocalEndpoint());

#if ENABLE_UDP_GSO
  if (KernelSupportsUdpGso(*pair.sender)) {
    EXPECT_TRUE(static_cast<UdpSocketPosix&>(*pair.sender)
                    .is_gso_supported_for_testing());
  }
#endif  // ENABLE_UDP_GSO

  for (size_t i = 0; i < kNumPackets; ++i) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(received, packets[i]) << "Mismatch at packet " << i;
  }
}

TEST(UdpSocketPosixTest, SendMessagesNonGsoIncreasingSizesFallsBackToMmsg) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());

  std::vector<std::vector<uint8_t>> packets(3);
  packets[0].assign(100, 0x11);
  packets[1].assign(200, 0x22);
  packets[2].assign(300, 0x33);

  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(MakeViews(packets),
                            pair.receiver->GetLocalEndpoint());

  for (size_t i = 0; i < packets.size(); ++i) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(received, packets[i]) << "Mismatch at packet " << i;
  }
}

TEST(UdpSocketPosixTest,
     SendMessagesWithInterleavedEmptyDatagramsDeliversAllInOrder) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());

  std::vector<std::vector<uint8_t>> packets(4);
  packets[0].assign(1200, 0x11);
  // packets[1] intentionally empty (0 bytes).
  packets[2].assign(1200, 0x22);
  packets[3].assign(1200, 0x33);

  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(MakeViews(packets),
                            pair.receiver->GetLocalEndpoint());

  for (size_t i = 0; i < packets.size(); ++i) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(received.size(), packets[i].size()) << "Size mismatch at " << i;
    EXPECT_EQ(received, packets[i]) << "Mismatch at packet " << i;
  }
}

TEST(UdpSocketPosixTest, SendMessagesWithOversizedDatagramCallsOnSendError) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());

  const std::vector<uint8_t> valid_packet(100, 0xaa);
  const std::vector<uint8_t> oversized_packet(70000, 0xbb);
  const std::array<ByteView, 2> views = {ByteView(valid_packet),
                                         ByteView(oversized_packet)};

  EXPECT_CALL(pair.sender_client, OnSendError(pair.sender.get(), _))
      .WillOnce([](UdpSocket*, const Error& error) {
        EXPECT_EQ(error.code(), Error::Code::kSocketSendFailure);
      });
  pair.sender->SendMessages(views, pair.receiver->GetLocalEndpoint());

  const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
  EXPECT_EQ(received, valid_packet);
}

#if ENABLE_UDP_GSO
TEST(UdpSocketPosixTest, SendMessagesGsoFailureFallsBackToMmsg) {
  LoopbackPair pair;
  ASSERT_NO_FATAL_FAILURE(pair.Init());

  auto& posix_sender = static_cast<UdpSocketPosix&>(*pair.sender);
  ASSERT_TRUE(posix_sender.is_gso_supported_for_testing());

  // On Linux, disabling UDP checksums (SO_NO_CHECK) causes the kernel to
  // reject UDP_SEGMENT GSO with EIO while still accepting normal sendmmsg().
  const int no_check = 1;
  if (setsockopt(posix_sender.GetHandle().fd, SOL_SOCKET, SO_NO_CHECK,
                 &no_check, sizeof(no_check)) != 0) {
    GTEST_SKIP() << "SO_NO_CHECK unavailable in test environment";
  }

  std::vector<std::vector<uint8_t>> packets(3);
  for (size_t i = 0; i < packets.size(); ++i) {
    packets[i].assign(1200, static_cast<uint8_t>(0x30 + i));
    packets[i][0] = static_cast<uint8_t>(i);
  }
  const std::vector<ByteView> views = MakeViews(packets);

  EXPECT_CALL(pair.sender_client, OnSendError(_, _)).Times(0);
  pair.sender->SendMessages(views, pair.receiver->GetLocalEndpoint());
  EXPECT_FALSE(posix_sender.is_gso_supported_for_testing());

  for (size_t i = 0; i < packets.size(); ++i) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(received, packets[i]) << "Mismatch at packet " << i;
  }

  // Subsequent sends should continue to succeed via sendmmsg().
  pair.sender->SendMessages(views, pair.receiver->GetLocalEndpoint());
  for (size_t i = 0; i < packets.size(); ++i) {
    const std::vector<uint8_t> received = ReceiveLoopbackPacket(*pair.receiver);
    EXPECT_EQ(received, packets[i]) << "Mismatch on second batch packet " << i;
  }
}
#endif  // ENABLE_UDP_GSO

}  // namespace
}  // namespace openscreen
