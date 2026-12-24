// Copyright 2025 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "platform/impl/platform_client.h"

#include <chrono>
#include <memory>
#include <thread>
#include <utility>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "platform/api/time.h"
#include "platform/impl/task_runner.h"
#include "platform/impl/tls_data_router.h"
#include "platform/impl/udp_socket_reader.h"
#include "platform/test/fake_clock.h"

namespace openscreen {

using ::testing::_;
using ::testing::Return;

// Default timeout for operations in tests.
const Clock::duration kDefaultTestTimeout = std::chrono::milliseconds(10);

// Mock for TaskRunner to inject and verify interactions.
class MockTaskRunnerImpl final : public TaskRunnerImpl {
 public:
  explicit MockTaskRunnerImpl(ClockNowFunctionPtr now_function)
      : TaskRunnerImpl(now_function) {}
  ~MockTaskRunnerImpl() override = default;

  MOCK_METHOD(void, PostPackagedTask, (TaskRunner::Task task), (override));
  MOCK_METHOD(void,
              PostPackagedTaskWithDelay,
              (TaskRunner::Task task, Clock::duration delay),
              (override));
  MOCK_METHOD(bool, IsRunningOnTaskRunner, (), (override));
  MOCK_METHOD(void, RunUntilStopped, (), (override));
  MOCK_METHOD(void, RequestStopSoon, (), (override));
};

class PlatformClientImplTest : public ::testing::Test {
 protected:
  PlatformClientImplTest() {
    // Ensure no instance exists before each test.
    if (PlatformClientImpl::GetInstance()) {
      PlatformClientImpl::ShutDown();
    }
    OSP_CHECK_EQ(PlatformClientImpl::GetInstance(), nullptr);
  }

  ~PlatformClientImplTest() {
    // Ensure cleanup if a test fails to call ShutDown.
    if (PlatformClientImpl::GetInstance()) {
      PlatformClientImpl::ShutDown();
    }
    OSP_CHECK_EQ(PlatformClientImpl::GetInstance(), nullptr);
  }
};

TEST_F(PlatformClientImplTest, CreateAndShutdown_DefaultTaskRunner) {
  EXPECT_EQ(PlatformClientImpl::GetInstance(), nullptr);

  PlatformClientImpl::Create(kDefaultTestTimeout);
  PlatformClientImpl* instance = PlatformClientImpl::GetInstance();
  EXPECT_NE(instance, nullptr);
  EXPECT_NE(&instance->GetTaskRunner(), nullptr);

  PlatformClientImpl::ShutDown();
  EXPECT_EQ(PlatformClientImpl::GetInstance(), nullptr);
}

TEST_F(PlatformClientImplTest, CreateAndShutdown_ProvidedTaskRunner) {
  EXPECT_EQ(PlatformClientImpl::GetInstance(), nullptr);
  auto mock_task_runner = std::make_unique<MockTaskRunnerImpl>(&FakeClock::now);

  // When the PlatformClientImpl is shut down, it will request its TaskRunner
  // to stop.
  EXPECT_CALL(*mock_task_runner, RequestStopSoon()).Times(1);
  EXPECT_CALL(*mock_task_runner, RunUntilStopped()).Times(0);

  const TaskRunner* mock_task_runner_ptr = mock_task_runner.get();
  PlatformClientImpl::Create(kDefaultTestTimeout, std::move(mock_task_runner));
  PlatformClientImpl* instance = PlatformClientImpl::GetInstance();
  EXPECT_NE(instance, nullptr);

  // Check that GetTaskRunner returns a reference to our mock.
  // Since GetTaskRunner() returns TaskRunner&, and we passed TaskRunnerImpl*,
  // we can check if the address matches.
  EXPECT_EQ(&instance->GetTaskRunner(), mock_task_runner_ptr);

  PlatformClientImpl::ShutDown();
  EXPECT_EQ(PlatformClientImpl::GetInstance(), nullptr);
}

TEST_F(PlatformClientImplTest,
       GetInstance_ReturnsNullBeforeCreateAndAfterShutdown) {
  EXPECT_EQ(PlatformClientImpl::GetInstance(), nullptr);

  PlatformClientImpl::Create(kDefaultTestTimeout);
  EXPECT_NE(PlatformClientImpl::GetInstance(), nullptr);

  PlatformClientImpl::ShutDown();
  EXPECT_EQ(PlatformClientImpl::GetInstance(), nullptr);
}

TEST_F(PlatformClientImplTest, ComponentInitialization_UdpSocketReader) {
  PlatformClientImpl::Create(kDefaultTestTimeout);
  PlatformClientImpl* instance = PlatformClientImpl::GetInstance();
  EXPECT_NE(instance, nullptr);

  // First call should initialize the UdpSocketReader.
  UdpSocketReader* reader1 = instance->udp_socket_reader();
  EXPECT_NE(reader1, nullptr);

  // Second call should return the same instance.
  UdpSocketReader* reader2 = instance->udp_socket_reader();
  EXPECT_EQ(reader1, reader2);

  PlatformClientImpl::ShutDown();
}

TEST_F(PlatformClientImplTest, ComponentInitialization_TlsDataRouter) {
  PlatformClientImpl::Create(kDefaultTestTimeout);
  PlatformClientImpl* instance = PlatformClientImpl::GetInstance();
  EXPECT_NE(instance, nullptr);

  // First call should initialize the TlsDataRouter.
  TlsDataRouter* router1 = instance->tls_data_router();
  EXPECT_NE(router1, nullptr);

  // Second call should return the same instance.
  TlsDataRouter* router2 = instance->tls_data_router();
  EXPECT_EQ(router1, router2);

  PlatformClientImpl::ShutDown();
}

}  // namespace openscreen
