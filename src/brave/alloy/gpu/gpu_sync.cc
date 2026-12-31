// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/gpu/gpu_sync.h"
#include "brave/alloy/thread_name.h"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <linux/sync_file.h>
#include <mutex>
#include <sys/ioctl.h>
#include <thread>
#include <utility>

namespace alloy::gpu {
namespace {

bool Info(int fd, sync_file_info* info) {
  int result;
  do {
    result = ioctl(fd, SYNC_IOC_FILE_INFO, info);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}

}  // namespace

bool IsSyncFile(int fd) {
  sync_file_info info = {};
  return fd >= 0 && Info(fd, &info);
}

FenceState ProbeSyncFile(int fd) {
  return internal::ProbeSyncFileWith(fd, poll, Info);
}

FenceState internal::ProbeSyncFileWith(int fd, decltype(&poll) poll_fence,
                                       bool (*read_info)(int, sync_file_info*)) {
  // Some dma_fence_array implementations update their status only after
  // sync_file_poll enables signaling on their child fences. Poll without
  // blocking, but use the ioctl to distinguish success from fence errors.
  pollfd descriptor{fd, POLLIN, 0};
  int result;
  do {
    result = poll_fence(&descriptor, 1, 0);
  } while (result < 0 && errno == EINTR);
  if (result < 0 || (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))) {
    return FenceState::kError;
  }
  sync_file_info info = {};
  if (!read_info(fd, &info) || info.status < 0) {
    return FenceState::kError;
  }
  return info.status ? FenceState::kComplete : FenceState::kPending;
}

struct GpuRetirements::State {
  struct Pending {
    std::vector<base::ScopedFD> resources;
    std::vector<base::ScopedFD> fences;
    std::function<void(bool)> done;
    bool failed = false;
  };

  explicit State(FenceProbe value) : probe(std::move(value)) {}

  // Drops the fences that have ended, so none is probed again, and remembers
  // failures. One failed fence says nothing about the consumers still pending.
  bool AllFencesEnded(Pending& item) const {
    std::erase_if(item.fences, [&](const base::ScopedFD& fd) {
      const auto result = probe(fd.get());
      item.failed |= result == FenceState::kError;
      return result != FenceState::kPending;
    });
    return item.fences.empty();
  }

  void Run() {
    ALLOY_NAME_THIS_THREAD("AlloyGpuFences");
    std::vector<Pending> active;
    for (;;) {
      {
        std::unique_lock lock(mutex);
        if (active.empty()) {
          cv.wait(lock, [this] { return stopping || !incoming.empty(); });
        }
        for (auto& item : incoming) {
          active.push_back(std::move(item));
        }
        incoming.clear();
        if (stopping) {
          lock.unlock();
          for (auto& item : active) {
            item.resources.clear();
            item.fences.clear();
            if (item.done) item.done(false);
          }
          return;
        }
      }
      for (auto it = active.begin(); it != active.end();) {
        if (AllFencesEnded(*it)) {
          const bool failed = it->failed;
          auto done = std::move(it->done);
          it = active.erase(it);
          if (done) done(!failed);
        } else {
          ++it;
        }
      }
      std::unique_lock lock(mutex);
      if (!active.empty()) {
        cv.wait_for(lock, std::chrono::milliseconds(5),
                    [this] { return stopping || !incoming.empty(); });
      }
    }
  }

  const FenceProbe probe;
  std::mutex mutex;
  std::condition_variable cv;
  bool stopping = false;
  std::vector<Pending> incoming;
};

GpuRetirements::GpuRetirements(FenceProbe probe)
    : state_(std::make_shared<State>(std::move(probe))) {
  std::thread([state = state_] { state->Run(); }).detach();
}

GpuRetirements::~GpuRetirements() { Stop(); }

void GpuRetirements::Stop() {
  {
    std::lock_guard lock(state_->mutex);
    state_->stopping = true;
  }
  state_->cv.notify_one();
}

void GpuRetirements::Retire(std::vector<base::ScopedFD> resources,
                            std::vector<base::ScopedFD> fences,
                            std::function<void(bool)> done) {
  bool stopped;
  {
    std::lock_guard lock(state_->mutex);
    stopped = state_->stopping;
    if (!stopped && !fences.empty()) {
      state_->incoming.push_back(
          {std::move(resources), std::move(fences), std::move(done)});
      state_->cv.notify_one();
      return;
    }
  }
  resources.clear();
  fences.clear();
  if (done) done(!stopped);
}

}  // namespace alloy::gpu
