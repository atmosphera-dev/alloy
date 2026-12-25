// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/gpu/gpu_buffer.h"
#include "brave/alloy/gpu/gpu_copy_drain.h"
#include "brave/alloy/gpu/gpu_recovery.h"
#include "brave/alloy/gpu/gpu_sync.h"
#include "brave/alloy/gpu/gpu_types.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::gpu {
namespace {

GpuAllocation MakeFakeStorage() {
  GpuAllocation a;
  a.layout = {123, kGpuArgb8888, 0, {{8, 0, 16}}};
  base::ScopedFD fd(memfd_create("alloy-gpu-unit-storage", MFD_CLOEXEC));
  EXPECT_EQ(0, ftruncate(fd.get(), 16));
  EXPECT_EQ(16, pwrite(fd.get(), "owned-pixels-123", 16, 0));
  a.planes.push_back(std::move(fd));
  a.acquire.reset(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
  return a;
}

// Results of one retirement, in order. More than one means `done` ran twice.
class RetirementLog {
 public:
  void Add(bool ok) {
    std::lock_guard lock(mutex_);
    results_.push_back(ok);
    cv_.notify_all();
  }
  bool WaitForFirst() {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5),
                        [&] { return !results_.empty(); });
  }
  std::vector<bool> results() const {
    std::lock_guard lock(mutex_);
    return results_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<bool> results_;
};

// Fence states by descriptor number. Unknown descriptors are complete.
class FenceScript {
 public:
  void Set(int fd, FenceState state) {
    std::lock_guard lock(mutex_);
    states_[fd] = state;
  }
  FenceState Probe(int fd) {
    std::lock_guard lock(mutex_);
    const auto found = states_.find(fd);
    const auto state =
        found == states_.end() ? FenceState::kComplete : found->second;
    if (state != FenceState::kPending) ++ended_probes_[fd];
    return state;
  }
  int ended_probes(int fd) const {
    std::lock_guard lock(mutex_);
    const auto found = ended_probes_.find(fd);
    return found == ended_probes_.end() ? 0 : found->second;
  }

 private:
  mutable std::mutex mutex_;
  std::map<int, FenceState> states_;
  std::map<int, int> ended_probes_;
};

// Returns after the worker has looked at every earlier item at least twice.
void PassWorkerTwice(GpuRetirements& retirements) {
  for (int pass = 0; pass < 2; ++pass) {
    base::ScopedFD ready(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
    // A high number cannot be mistaken for a descriptor the worker has closed.
    std::vector<base::ScopedFD> marker;
    marker.emplace_back(fcntl(ready.get(), F_DUPFD_CLOEXEC, 512));
    ASSERT_TRUE(marker.back().is_valid());
    auto log = std::make_shared<RetirementLog>();
    retirements.Retire({}, std::move(marker), [log](bool ok) { log->Add(ok); });
    ASSERT_TRUE(log->WaitForFirst());
  }
}

TEST(AlloyGpuLayout, ValidatesAdapterPathAndSourceBounds) {
  EXPECT_TRUE(GpuAdapterPath("/dev/dri/renderD128"));
  EXPECT_TRUE(GpuAdapterPath("/dev/dri/renderD255"));
  for (const char* path :
       {"", "/dev/null", "/dev/dri/card0", "/dev/dri/renderD",
        "/dev/dri/renderD128/../x", "renderD128", "/dev/dri/renderD12a"}) {
    EXPECT_FALSE(GpuAdapterPath(path)) << path;
  }

  GpuAllocation fake = MakeFakeStorage();
  uint64_t bytes = 0;
  EXPECT_TRUE(GpuLayoutBytes(fake.layout, 2, 2, &bytes));
  EXPECT_EQ(16u, bytes);
  EXPECT_FALSE(GpuLayoutBytes(fake.layout, 3, 2, &bytes));
  EXPECT_FALSE(GpuLayoutBytes(fake.layout, 2, 3, &bytes));

  auto aux = fake.layout;
  aux.planes.push_back({1, 4, 8});
  EXPECT_TRUE(GpuLayoutBytes(aux, 2, 2, &bytes));
  EXPECT_EQ(24u, bytes);
  aux.planes[1].offset = 8;
  EXPECT_FALSE(GpuLayoutBytes(aux, 2, 2, &bytes));

  GpuSource source{2, 2, kGpuArgb8888, 0, {fake.planes[0].get()}, {{8, 0, 16}}};
  EXPECT_TRUE(ValidateGpuSource(source));
  source.coded_width = 4;
  source.coded_height = 4;
  source.x = 1;
  source.y = 1;
  EXPECT_TRUE(ValidateGpuSource(source));
  source.x = 3;
  EXPECT_FALSE(ValidateGpuSource(source));
  source.x = -1;
  EXPECT_FALSE(ValidateGpuSource(source));
  source.x = 0;
  source.handles.clear();
  EXPECT_FALSE(ValidateGpuSource(source));
}

TEST(AlloyGpuLayout, RejectsMemfdAndEventfdAtNativeHandleValidation) {
  GpuAllocation fake = MakeFakeStorage();
  EXPECT_FALSE(ValidateGpuHandles(fake));
  EXPECT_EQ(nullptr, CreateNativeGpuCopier(""));
  EXPECT_EQ(nullptr, CreateNativeGpuCopier("/dev/null"));
  EXPECT_EQ(nullptr, CreateNativeGpuCopier("/dev/dri/renderD99999999"));
}

TEST(AlloyGpuCopyDrain, FinishesExactlyOnce) {
  GpuCopyDrain drain;
  int calls = 0;
  auto finish = [&] { ++calls; };
  drain.Drain(finish);
  drain.Drain(finish);
  EXPECT_EQ(1, calls);
}

TEST(AlloyGpuBuffer, RetainsPastOwnerAndDuplicatesCloexecHandles) {
  auto storage = MakeFakeStorage();
  int released = 0;
  auto retirements = std::make_shared<GpuRetirements>();
  auto buffer = MakeValidatedGpuBuffer(
      std::move(storage), retirements, [&] { ++released; });
  ASSERT_TRUE(buffer);
  retirements.reset();

  EXPECT_EQ(123u, buffer->GetAdapterDevice());
  EXPECT_EQ(kGpuArgb8888, buffer->GetDrmFormat());
  EXPECT_EQ(0u, buffer->GetModifier());
  EXPECT_EQ(1u, buffer->GetPlaneCount());
  EXPECT_EQ(8u, buffer->GetPlaneStride(0));
  EXPECT_EQ(0u, buffer->GetPlaneOffset(0));
  EXPECT_EQ(0u, buffer->GetPlaneStride(1));
  EXPECT_EQ(0u, buffer->GetPlaneOffset(1));
  EXPECT_EQ(-1, buffer->CopyPlaneHandle(1));

  base::ScopedFD plane(buffer->CopyPlaneHandle(0));
  base::ScopedFD acquire(buffer->CopyAcquireFence());
  ASSERT_TRUE(plane.is_valid());
  ASSERT_TRUE(acquire.is_valid());
  EXPECT_TRUE(fcntl(plane.get(), F_GETFD) & FD_CLOEXEC);
  EXPECT_TRUE(fcntl(acquire.get(), F_GETFD) & FD_CLOEXEC);
  EXPECT_FALSE(buffer->AddReleaseFence(plane.get()));
  EXPECT_FALSE(buffer->AddReleaseFence(-1));
  EXPECT_EQ(0, released);

  buffer = nullptr;
  EXPECT_EQ(1, released);

  std::array<char, 16> pixels = {};
  ASSERT_EQ(16, pread(plane.get(), pixels.data(), 16, 0));
  EXPECT_EQ(0, memcmp(pixels.data(), "owned-pixels-123", 16));
}

TEST(AlloyGpuBuffer, NullRetirementsReleasesImmediatelyAndReturnsNull) {
  int released = 0;
  auto buffer = MakeValidatedGpuBuffer(
      MakeFakeStorage(), nullptr, [&] { ++released; });
  EXPECT_EQ(nullptr, buffer);
  EXPECT_EQ(1, released);
}

TEST(AlloyGpuBuffer, MultipleThreadSafeReleaseFencesGateRetirement) {
  auto storage = MakeFakeStorage();
  const int owned_fd = storage.planes[0].get();
  base::ScopedFD f1(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  base::ScopedFD f2(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  ASSERT_TRUE(f1.is_valid() && f2.is_valid());

  std::mutex mutex;
  std::condition_variable cv;
  int released = 0;
  auto retirements = std::make_shared<GpuRetirements>([](int fd) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 && (p.revents & POLLIN) ? FenceState::kComplete
                                                       : FenceState::kPending;
  });
  auto buffer = MakeValidatedGpuBuffer(
      std::move(storage), retirements,
      [&] {
        std::lock_guard lock(mutex);
        ++released;
        cv.notify_one();
      },
      [](int) { return true; });
  ASSERT_TRUE(buffer);

  // Register both fences from separate threads before dropping buffer ref.
  std::thread t1([&] { EXPECT_TRUE(buffer->AddReleaseFence(f1.get())); });
  std::thread t2([&] { EXPECT_TRUE(buffer->AddReleaseFence(f2.get())); });
  t1.join();
  t2.join();

  const uint64_t one = 1;
  ASSERT_EQ(8, write(f1.get(), &one, sizeof(one)));
  buffer = nullptr;

  // Barrier item confirms worker already inspected the pending fence.
  bool marker_done = false;
  std::vector<base::ScopedFD> marker;
  marker.emplace_back(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
  retirements->Retire({}, std::move(marker), [&](bool ok) {
    EXPECT_TRUE(ok);
    std::lock_guard lock(mutex);
    marker_done = true;
    cv.notify_one();
  });
  {
    std::unique_lock lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return marker_done; }));
    EXPECT_EQ(0, released);
  }
  EXPECT_NE(-1, fcntl(owned_fd, F_GETFD));

  ASSERT_EQ(8, write(f2.get(), &one, sizeof(one)));
  {
    std::unique_lock lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                            [&] { return released == 1; }));
  }
  EXPECT_EQ(-1, fcntl(owned_fd, F_GETFD));
}

TEST(AlloyGpuBuffer, FailedFenceCallsFailedCallbackAndClosesOwnedFd) {
  auto storage = MakeFakeStorage();
  const int owned_fd = storage.planes[0].get();
  base::ScopedFD broken(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
  base::ScopedFD pending(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  auto log = std::make_shared<RetirementLog>();
  auto retirements = std::make_shared<GpuRetirements>([](int fd) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 ? FenceState::kError : FenceState::kPending;
  });
  std::atomic<int> released{0};
  auto buffer = MakeValidatedGpuBuffer(
      std::move(storage), retirements, [&] { ++released; },
      [](int) { return true; }, [log] { log->Add(false); });
  ASSERT_TRUE(buffer->AddReleaseFence(broken.get()));
  ASSERT_TRUE(buffer->AddReleaseFence(pending.get()));
  buffer = nullptr;

  // The other consumer may still read the storage.
  PassWorkerTwice(*retirements);
  EXPECT_EQ(0u, log->results().size());
  EXPECT_NE(-1, fcntl(owned_fd, F_GETFD));

  const uint64_t one = 1;
  ASSERT_EQ(8, write(pending.get(), &one, sizeof(one)));
  ASSERT_TRUE(log->WaitForFirst());
  EXPECT_EQ(std::vector<bool>{false}, log->results());
  EXPECT_EQ(0, released.load());
  EXPECT_EQ(-1, fcntl(owned_fd, F_GETFD));
}

TEST(AlloyGpuRetirements, FailedFenceHoldsStorageUntilEveryFenceEnds) {
  for (const bool failed_first : {true, false}) {
    for (const FenceState last : {FenceState::kComplete, FenceState::kError}) {
      SCOPED_TRACE(testing::Message() << "failed_first=" << failed_first
                                      << " last=" << static_cast<int>(last));
      auto script = std::make_shared<FenceScript>();
      base::ScopedFD storage(memfd_create("storage", MFD_CLOEXEC));
      base::ScopedFD broken(eventfd(0, EFD_CLOEXEC));
      base::ScopedFD pending(eventfd(0, EFD_CLOEXEC));
      const int storage_fd = storage.get();
      const int broken_fd = broken.get();
      const int pending_fd = pending.get();
      script->Set(broken_fd, FenceState::kError);
      script->Set(pending_fd, FenceState::kPending);

      std::vector<base::ScopedFD> resources, fences;
      resources.push_back(std::move(storage));
      fences.push_back(std::move(failed_first ? broken : pending));
      fences.push_back(std::move(failed_first ? pending : broken));
      auto log = std::make_shared<RetirementLog>();
      GpuRetirements retirements([script](int fd) { return script->Probe(fd); });
      retirements.Retire(std::move(resources), std::move(fences),
                         [log](bool ok) { log->Add(ok); });

      PassWorkerTwice(retirements);
      EXPECT_EQ(0u, log->results().size());
      EXPECT_NE(-1, fcntl(storage_fd, F_GETFD));
      EXPECT_EQ(1, script->ended_probes(broken_fd));

      script->Set(pending_fd, last);
      ASSERT_TRUE(log->WaitForFirst());
      PassWorkerTwice(retirements);
      EXPECT_EQ(std::vector<bool>{false}, log->results());
      EXPECT_EQ(-1, fcntl(storage_fd, F_GETFD));
      EXPECT_EQ(1, script->ended_probes(broken_fd));
      EXPECT_EQ(1, script->ended_probes(pending_fd));
    }
  }
}

TEST(AlloyGpuRetirements, CompletedFenceIsNotProbedAgain) {
  auto script = std::make_shared<FenceScript>();
  base::ScopedFD completed(eventfd(0, EFD_CLOEXEC));
  base::ScopedFD pending(eventfd(0, EFD_CLOEXEC));
  const int completed_fd = completed.get();
  const int pending_fd = pending.get();
  script->Set(completed_fd, FenceState::kComplete);
  script->Set(pending_fd, FenceState::kPending);
  std::vector<base::ScopedFD> fences;
  fences.push_back(std::move(completed));
  fences.push_back(std::move(pending));
  auto log = std::make_shared<RetirementLog>();
  GpuRetirements retirements([script](int fd) { return script->Probe(fd); });
  retirements.Retire({}, std::move(fences), [log](bool ok) { log->Add(ok); });

  PassWorkerTwice(retirements);
  EXPECT_EQ(0u, log->results().size());
  EXPECT_EQ(1, script->ended_probes(completed_fd));

  script->Set(pending_fd, FenceState::kComplete);
  ASSERT_TRUE(log->WaitForFirst());
  EXPECT_EQ(std::vector<bool>{true}, log->results());
}

TEST(AlloyGpuBuffer, StoppingRetirementsSettlesPendingFenceAsFailure) {
  auto storage = MakeFakeStorage();
  base::ScopedFD pending(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  auto result = std::make_shared<std::promise<bool>>();
  auto future = result->get_future();
  auto retirements = std::make_shared<GpuRetirements>([](int fd) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 ? FenceState::kError : FenceState::kPending;
  });
  auto buffer = MakeValidatedGpuBuffer(
      std::move(storage), retirements, [result] { result->set_value(true); },
      [](int) { return true; }, [result] { result->set_value(false); });
  ASSERT_TRUE(buffer->AddReleaseFence(pending.get()));
  buffer = nullptr;
  retirements.reset();
  ASSERT_EQ(std::future_status::ready,
            future.wait_for(std::chrono::seconds(2)));
  EXPECT_FALSE(future.get());
}

TEST(AlloyGpuRecovery, BackoffForgivenessModeResetAndGiveUp) {
  const base::TimeTicks start = base::TimeTicks() + base::Seconds(1);
  constexpr GpuRecovery::Service kHw1{1, 1, true};
  constexpr GpuRecovery::Service kHw2{2, 1, true};
  constexpr GpuRecovery::Service kSw{3, 2, false};
  constexpr GpuRecovery::Budget kBudget{3, base::Minutes(5)};

  GpuRecovery recovery(true);
  auto now = start;
  recovery.PictureFailed(kHw1, kBudget, now);
  EXPECT_EQ(GpuRecovery::State::kCpu, recovery.state());
  EXPECT_FALSE(recovery.BeginRetry(kHw1, now, true));
  EXPECT_FALSE(recovery.BeginRetry(kHw1, now + base::Milliseconds(99), true));
  EXPECT_FALSE(recovery.BeginRetry(kSw, now + base::Milliseconds(100), true));
  EXPECT_FALSE(recovery.BeginRetry(kHw1, now + base::Milliseconds(100), false));
  ASSERT_TRUE(recovery.BeginRetry(kHw1, now + base::Milliseconds(100), true));
  recovery.GpuPicture();
  EXPECT_EQ(GpuRecovery::State::kGpu, recovery.state());

  // Second failure requires 200ms backoff (successful retry does not forgive).
  now += base::Milliseconds(100);
  recovery.PictureFailed(kHw1, kBudget, now);
  EXPECT_FALSE(recovery.BeginRetry(kHw1, now + base::Milliseconds(199), true));
  ASSERT_TRUE(recovery.BeginRetry(kHw1, now + base::Milliseconds(200), true));
  recovery.GpuPicture();

  // Third failure latches kCpuOnly permanently.
  now += base::Milliseconds(200);
  recovery.PictureFailed(kHw1, kBudget, now);
  EXPECT_EQ(GpuRecovery::State::kCpuOnly, recovery.state());
  EXPECT_FALSE(recovery.BeginRetry(kHw2, now + base::Hours(1), true));

  // Forgiveness & mode change reset.
  GpuRecovery forgiven(true);
  forgiven.ProcessCrashed(kHw1, kBudget, start);
  forgiven.ProcessCrashed(kHw2, kBudget, start);
  forgiven.ProcessCrashed({3, 1, true}, kBudget, start + kBudget.forgiveness);
  EXPECT_EQ(GpuRecovery::State::kCpu, forgiven.state());
  forgiven.ProcessCrashed({4, 2, false}, kBudget, start + kBudget.forgiveness);
  forgiven.ProcessCrashed({5, 2, false}, kBudget, start + kBudget.forgiveness);
  EXPECT_EQ(GpuRecovery::State::kCpu, forgiven.state());
  forgiven.ProcessCrashed({6, 2, false}, kBudget, start + kBudget.forgiveness);
  EXPECT_EQ(GpuRecovery::State::kCpuOnly, forgiven.state());

  // Startup CPU-only never retries.
  GpuRecovery cpu_only(false);
  cpu_only.ProcessCrashed(kHw1, kBudget, start);
  EXPECT_EQ(GpuRecovery::State::kCpuOnly, cpu_only.state());
  EXPECT_FALSE(cpu_only.BeginRetry(kHw2, start, true));
}

}  // namespace
}  // namespace alloy::gpu
