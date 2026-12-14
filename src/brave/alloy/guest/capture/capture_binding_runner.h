// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_BINDING_RUNNER_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_BINDING_RUNNER_H_

#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"

namespace alloy::capture {

// The sequence of one guest-view capture binding (v3 section 1, row 6):
// provider callbacks and the binding's queued effects run here, in posting
// order (delayed tasks once due). It runs on its own std::thread, as the
// guest media client does, so a guest binding needs no CefInitialize and no
// base thread pool. Quit, from any thread including its own, lets the tasks
// already due run, then the thread exits by itself; later posts are refused.
class CaptureBindingRunner final : public base::SingleThreadTaskRunner {
 public:
  static scoped_refptr<CaptureBindingRunner> Start(std::string name);

  bool PostDelayedTask(const base::Location& from_here,
                       base::OnceClosure task,
                       base::TimeDelta delay) override;
  bool PostNonNestableDelayedTask(const base::Location& from_here,
                                  base::OnceClosure task,
                                  base::TimeDelta delay) override;
  bool RunsTasksInCurrentSequence() const override;

  void Quit();
  // Tests: blocks until the thread exited. Never on the runner's thread.
  void WaitUntilExited();

 private:
  CaptureBindingRunner();
  ~CaptureBindingRunner() override;
  void Run(std::string name);

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  // Ordered by due time, then by posting order.
  std::map<std::pair<base::TimeTicks, uint64_t>, base::OnceClosure> tasks_;
  uint64_t next_ = 0;
  bool quit_ = false;
  bool exited_ = false;
  std::thread::id thread_;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_BINDING_RUNNER_H_
