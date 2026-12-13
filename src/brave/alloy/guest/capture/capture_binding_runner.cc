// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/capture_binding_runner.h"

#include <pthread.h>

#include <vector>

namespace alloy::capture {

scoped_refptr<CaptureBindingRunner> CaptureBindingRunner::Start(
    std::string name) {
  auto runner = base::WrapRefCounted(new CaptureBindingRunner());
  std::unique_lock lock(runner->mutex_);
  std::thread([runner, name = std::move(name)]() mutable {
    runner->Run(std::move(name));
  }).detach();
  runner->wake_.wait(lock, [&] { return runner->thread_ != std::thread::id(); });
  return runner;
}

CaptureBindingRunner::CaptureBindingRunner() = default;
CaptureBindingRunner::~CaptureBindingRunner() = default;

bool CaptureBindingRunner::PostDelayedTask(const base::Location&,
                                           base::OnceClosure task,
                                           base::TimeDelta delay) {
  {
    std::lock_guard lock(mutex_);
    if (quit_ || !task) {
      return false;
    }
    const auto due = delay.is_positive() ? base::TimeTicks::Now() + delay
                                         : base::TimeTicks();
    tasks_.emplace(std::make_pair(due, next_++), std::move(task));
  }
  wake_.notify_all();
  return true;
}

bool CaptureBindingRunner::PostNonNestableDelayedTask(
    const base::Location& from_here,
    base::OnceClosure task,
    base::TimeDelta delay) {
  return PostDelayedTask(from_here, std::move(task), delay);  // Never nests.
}

bool CaptureBindingRunner::RunsTasksInCurrentSequence() const {
  std::lock_guard lock(mutex_);
  return std::this_thread::get_id() == thread_;
}

void CaptureBindingRunner::Quit() {
  {
    std::lock_guard lock(mutex_);
    quit_ = true;
  }
  wake_.notify_all();
}

void CaptureBindingRunner::WaitUntilExited() {
  std::unique_lock lock(mutex_);
  CHECK_NE(std::this_thread::get_id(), thread_);
  wake_.wait(lock, [this] { return exited_; });
}

void CaptureBindingRunner::Run(std::string name) {
  pthread_setname_np(pthread_self(), name.substr(0, 15).c_str());
  {
    std::lock_guard lock(mutex_);
    thread_ = std::this_thread::get_id();
  }
  wake_.notify_all();
  {
    base::SingleThreadTaskRunner::CurrentDefaultHandle current(this);
    std::unique_lock lock(mutex_);
    while (true) {
      const auto now = base::TimeTicks::Now();
      if (!tasks_.empty() && tasks_.begin()->first.first <= now) {
        auto task = std::move(tasks_.begin()->second);
        tasks_.erase(tasks_.begin());
        lock.unlock();
        std::move(task).Run();
        task.Reset();  // Bound state is released on this thread.
        lock.lock();
        continue;
      }
      if (quit_) {
        break;
      }
      if (tasks_.empty()) {
        wake_.wait(lock);
      } else {
        const auto wait = tasks_.begin()->first.first - now;
        wake_.wait_for(lock, std::chrono::microseconds(wait.InMicroseconds() + 1));
      }
    }
    // Tasks not yet due when the runner quit are released here.
    auto dropped = std::move(tasks_);
    lock.unlock();
    dropped.clear();
  }
  {
    std::lock_guard lock(mutex_);
    exited_ = true;
  }
  wake_.notify_all();
  // The thread's reference to this runner is released by the caller's
  // closure once Run returns.
}

}  // namespace alloy::capture
