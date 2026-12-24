// Copyright (c) 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "platform/impl/platform_client.h"

#ifdef __ANDROID__
#include <errno.h>
#include <string.h>
#include <sys/resource.h>
#endif

#include <chrono>
#include <functional>
#include <utility>
#include <vector>

#include "platform/base/trivial_clock_traits.h"
#include "platform/impl/socket_handle_waiter_posix.h"
#include "platform/impl/udp_socket_reader.h"
#include "util/osp_logging.h"

namespace openscreen {

using clock_operators::operator<<;

// static
PlatformClientImpl* PlatformClientImpl::instance_ = nullptr;

// static
void PlatformClientImpl::Create(Clock::duration networking_operation_timeout,
                                std::unique_ptr<TaskRunnerImpl> task_runner) {
  SetInstance(new PlatformClientImpl(networking_operation_timeout,
                                     std::move(task_runner)));
}

// static
void PlatformClientImpl::Create(Clock::duration networking_operation_timeout) {
  SetInstance(new PlatformClientImpl(networking_operation_timeout));
}

// static
void PlatformClientImpl::ShutDown() {
  OSP_CHECK(instance_);
  delete instance_;
  instance_ = nullptr;
}

TlsDataRouter* PlatformClientImpl::tls_data_router() {
  std::call_once(tls_data_router_initialization_, [this]() {
    tls_data_router_ = std::make_unique<TlsDataRouter>(socket_handle_waiter());
    tls_data_router_created_.store(true);
  });
  return tls_data_router_.get();
}

UdpSocketReader* PlatformClientImpl::udp_socket_reader() {
  std::call_once(udp_socket_reader_initialization_, [this]() {
    udp_socket_reader_ =
        std::make_unique<UdpSocketReader>(*socket_handle_waiter());
  });
  return udp_socket_reader_.get();
}

TaskRunner& PlatformClientImpl::GetTaskRunner() {
  return *task_runner_;
}

PlatformClientImpl::~PlatformClientImpl() {
  OSP_DVLOG << "Shutting down the Task Runner...";
  task_runner_->RequestStopSoon();
  if (task_runner_thread_ && task_runner_thread_->joinable()) {
    task_runner_thread_->join();
    OSP_DVLOG << "\tTask Runner shutdown complete!";
  }

  OSP_DVLOG << "Shutting down network operations...";
  networking_loop_running_.store(false);
  networking_loop_thread_.join();
  OSP_DVLOG << "\tNetwork operation shutdown complete!";
}

// static
void PlatformClientImpl::SetInstance(PlatformClientImpl* instance) {
  OSP_CHECK(!instance_);
  instance_ = instance;
}

PlatformClientImpl::PlatformClientImpl(
    Clock::duration networking_operation_timeout)
    : task_runner_(new TaskRunnerImpl(Clock::now)),
      networking_loop_timeout_(networking_operation_timeout),
      networking_loop_thread_(&PlatformClientImpl::RunNetworkLoopUntilStopped,
                              this),
      task_runner_thread_(
          std::thread(&TaskRunnerImpl::RunUntilStopped, task_runner_.get())) {}

PlatformClientImpl::PlatformClientImpl(
    Clock::duration networking_operation_timeout,
    std::unique_ptr<TaskRunnerImpl> task_runner)
    : task_runner_(std::move(task_runner)),
      networking_loop_timeout_(networking_operation_timeout),
      networking_loop_thread_(&PlatformClientImpl::RunNetworkLoopUntilStopped,
                              this) {}

SocketHandleWaiterImpl* PlatformClientImpl::socket_handle_waiter() {
  std::call_once(waiter_initialization_, [this]() {
    waiter_ = std::make_unique<SocketHandleWaiterImpl>(&Clock::now);
    waiter_created_.store(true);
  });
  return waiter_.get();
}

void PlatformClientImpl::RunNetworkLoopUntilStopped() {
#ifdef __ANDROID__
  // On Android, PlatformClientImpl may be constructed from a background
  // priority thread (e.g. THREAD_PRIORITY_BACKGROUND, nice +10) in the
  // embedding app, and the networking thread inherits that nice value. Under
  // load, the scheduler can then starve this thread, delaying socket
  // processing past the poll() timeout budget and stalling incoming RTP/RTCP
  // packets. Boost it to THREAD_PRIORITY_AUDIO (-16) to match the embedder's
  // task runner thread. Android apps are allowed to raise their own thread
  // priority this way.
  //
  // This is intentionally Android-only: on desktop Linux, lowering the nice
  // value requires CAP_SYS_NICE or a raised RLIMIT_NICE, which unprivileged
  // processes typically lack, and on other POSIX systems (e.g. macOS)
  // setpriority(PRIO_PROCESS, 0, ...) renices the entire process rather than
  // just the calling thread.
  if (setpriority(PRIO_PROCESS, 0, -16) != 0) {
    OSP_LOG_ERROR << "Failed to set network loop thread priority: "
                  << strerror(errno);
  }
#endif
#if OSP_DCHECK_IS_ON()
  Clock::time_point last_time = Clock::now();
  int iterations = 0;
#endif
  while (networking_loop_running_.load()) {
#if OSP_DCHECK_IS_ON()
    ++iterations;
    const Clock::time_point current_time = Clock::now();
    const Clock::duration delta = current_time - last_time;
    if (delta > std::chrono::seconds(1)) {
      OSP_DCHECK_GT(iterations, 0);
      OSP_VLOG << "network loop execution time averaged "
               << (delta / iterations) << " over the last second.";
      last_time = current_time;
      iterations = 0;
    }
#endif
    if (!waiter_created_.load()) {
      std::this_thread::sleep_for(networking_loop_timeout_);
      continue;
    }
    const Error process_error =
        socket_handle_waiter()->ProcessHandles(networking_loop_timeout_);

    // We may receive an "again" error code if there were no sockets to process.
    if (process_error.code() == Error::Code::kAgain) {
      std::this_thread::sleep_for(networking_loop_timeout_);
      continue;

      // If there is a socket error it should be handled elsewhere. Just log
      // the error here.
    } else if (!process_error.ok()) {
      OSP_LOG_ERROR << "error occurred while processing handles. error="
                    << process_error;
    }
  }
}

}  // namespace openscreen
