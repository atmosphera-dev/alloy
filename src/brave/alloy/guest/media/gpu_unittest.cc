// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/gpu_pool.h"
#include "brave/alloy/guest/media/gpu_sync.h"
#include "brave/alloy/guest/stream/gpu_recovery.h"
#include "brave/alloy/guest/stream/picture_pools.h"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <mutex>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include "testing/gtest/include/gtest/gtest.h"
namespace alloy::guest::media {
namespace {
const Owner kOwner{1, 2, 3, 4};
GpuLayout Layout() { return {123, kGpuArgb8888, 0, {{8, 0, 16}}}; }
base::ScopedFD Memory() {
  base::ScopedFD fd(memfd_create("fake-gpu-owned", MFD_CLOEXEC));
  if (fd.is_valid() && ftruncate(fd.get(), 16)) fd.reset();
  return fd;
}
class FakeCopier final : public GpuCopier {
 public:
  bool Copy(const GpuSource& source, GpuAllocation* result) override {
    ++calls;
    if (fail || source.handles.size() != 1) return false;
    std::array<char, 16> pixels;
    if (pread(source.handles[0], pixels.data(), 16, 0) != 16) return false;
    auto owned = Memory();
    if (!owned.is_valid() || pwrite(owned.get(), pixels.data(), 16, 0) != 16) return false;
    result->layout = layout;
    result->planes.push_back(std::move(owned));
    result->acquire.reset(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
    completed_source_read = true;
    return result->acquire.is_valid();
  }
  GpuLayout layout = Layout();
  bool fail = false, completed_source_read = false;
  int calls = 0;
};
struct Fixture {
  Fixture() : copier(std::make_unique<FakeCopier>()), raw(copier.get()), source_fd(Memory()) {
    source = {2, 2, kGpuArgb8888, 0, {source_fd.get()}, {{8, 0, 16}}};
    EXPECT_EQ(16, pwrite(source_fd.get(), "owned-pixels-1234", 16, 0));
  }
  std::unique_ptr<FakeCopier> copier;
  FakeCopier* raw;
  base::ScopedFD source_fd;
  GpuSource source;
};
TEST(GuestGpuLayout, NegotiatedFormatPlanesAndAdapterRoundtrip) {
  std::string text;
  ASSERT_TRUE(PackGpuLayout(Layout(), &text));
  GpuLayout result;
  ASSERT_TRUE(UnpackGpuLayout(text, &result)); EXPECT_EQ(Layout(), result);
  uint64_t bytes = 0;
  EXPECT_TRUE(GpuLayoutBytes(result, 2, 2, &bytes)); EXPECT_EQ(16u, bytes);
  EXPECT_TRUE(GpuAdapterPath("/dev/dri/renderD128"));
  for (const char* path : {"/dev/dri/card0", "/dev/dri/renderD", "/dev/dri/renderD128/../x", "renderD128"})
    EXPECT_FALSE(GpuAdapterPath(path));
}
TEST(GuestGpuLayout, RejectsOverflowWrongFormatPlaneCountAndExtents) {
  uint64_t bytes = 0;
  EXPECT_FALSE(GpuLayoutBytes(Layout(), 3, 2, &bytes));
  EXPECT_FALSE(GpuLayoutBytes(Layout(), 2, 3, &bytes));
  auto value = Layout(); value.adapter = 0; EXPECT_FALSE(GpuLayoutBytes(value, 2, 2, &bytes));
  value = Layout(); value.format = kGpuAbgr8888; EXPECT_FALSE(GpuLayoutBytes(value, 2, 2, &bytes));
  value = Layout(); value.planes[0].offset = UINT64_MAX; EXPECT_FALSE(GpuLayoutBytes(value, 2, 2, &bytes));
  value = Layout(); value.planes[0].size = UINT64_MAX; EXPECT_FALSE(GpuLayoutBytes(value, 2, 2, &bytes));
  value = Layout(); value.planes.resize(5, value.planes[0]); EXPECT_FALSE(GpuLayoutBytes(value, 2, 2, &bytes));
  value = Layout(); value.planes.clear(); EXPECT_FALSE(GpuLayoutBytes(value, 2, 2, &bytes));
}
TEST(GuestGpuLayout, AuxiliaryPlanesHaveIndependentBoundsAndConservativeCredits) {
  auto value = Layout(); value.planes.push_back({1, 4, 8});
  uint64_t bytes = 0;
  EXPECT_TRUE(GpuLayoutBytes(value, 2, 2, &bytes)); EXPECT_EQ(24u, bytes);
  value.planes[1].offset = 8; EXPECT_FALSE(GpuLayoutBytes(value, 2, 2, &bytes));
}
TEST(GuestGpuLayout, PaddedSourceCropsAreBoundedBeforeNativeImport) {
  Fixture f;
  EXPECT_TRUE(ValidateGpuSource(f.source));
  f.source.coded_width = 4; f.source.coded_height = 4; f.source.x = f.source.y = 1;
  EXPECT_TRUE(ValidateGpuSource(f.source));
  f.source.x = 3; EXPECT_FALSE(ValidateGpuSource(f.source));
  f.source.x = -1; EXPECT_FALSE(ValidateGpuSource(f.source));
  f.source.x = 0; f.source.handles.clear(); EXPECT_FALSE(ValidateGpuSource(f.source));
}
TEST(GuestGpuPool, OwnsDifferentStorageAndCompletesCopyBeforeSourceReturn) {
  Fixture f; GpuPool pool(std::move(f.copier)); ASSERT_TRUE(pool.Configure(2, 32));
  auto frame = pool.Capture(kOwner, 1, 0, f.source, 123, 120, 987); ASSERT_TRUE(frame);
  EXPECT_TRUE(f.raw->completed_source_read);
  ASSERT_EQ(2u, pool.Handles(frame->token).size());
  ASSERT_EQ(16, pwrite(f.source_fd.get(), "changed-after!!!", 16, 0));
  std::array<char, 16> actual;
  ASSERT_EQ(16, pread(pool.Handles(frame->token)[0], actual.data(), 16, 0));
  EXPECT_EQ(0, memcmp(actual.data(), "owned-pixels-1234", 16));
  EXPECT_EQ(120u, frame->reference_time_us); EXPECT_EQ(987, frame->source_time_us);
  std::string text; ASSERT_TRUE(stream::PackFrame(*frame, &text));
  stream::FrameInfo decoded; ASSERT_TRUE(stream::UnpackFrame(kOwner, text, &decoded));
  EXPECT_EQ(Layout(), decoded.gpu); EXPECT_EQ(0u, decoded.stride); EXPECT_EQ(16u, decoded.bytes);
}
TEST(GuestGpuPool, AllSlotsHeldDropsWithoutTouchingSourceOrOverwriting) {
  Fixture f; GpuPool pool(std::move(f.copier)); ASSERT_TRUE(pool.Configure(1, 16));
  auto first = pool.Capture(kOwner, 1, 0, f.source, 1, {}, 0); ASSERT_TRUE(first);
  EXPECT_FALSE(pool.Capture(kOwner, 1, 0, f.source, 2, {}, 0)); EXPECT_EQ(1, f.raw->calls);
  ASSERT_TRUE(pool.Release(kOwner, first->token));
  auto next = pool.Capture(kOwner, 1, 0, f.source, 3, {}, 0); ASSERT_TRUE(next);
  EXPECT_EQ(3u, next->sequence); EXPECT_EQ(1u, next->dropped); EXPECT_NE(first->token, next->token);
}
TEST(GuestGpuPool, OldGenerationLeasesRemainChargedAndWrongOwnersCannotRelease) {
  Fixture f; GpuPool pool(std::move(f.copier)); ASSERT_TRUE(pool.Configure(2, 16));
  auto first = pool.Capture(kOwner, 1, 0, f.source, 1, {}, 0); ASSERT_TRUE(first);
  auto replacement = kOwner; ++replacement.document;
  EXPECT_FALSE(pool.Capture(replacement, 2, 0, f.source, 2, {}, 0));
  EXPECT_FALSE(pool.Release(replacement, first->token)); ASSERT_TRUE(pool.Release(kOwner, first->token));
  auto next = pool.Capture(replacement, 2, 0, f.source, 3, {}, 0); ASSERT_TRUE(next);
  EXPECT_FALSE(pool.Release(kOwner, first->token)); EXPECT_FALSE(pool.Release(kOwner, next->token));
  EXPECT_TRUE(pool.Release(replacement, next->token)); EXPECT_FALSE(pool.Release(replacement, next->token));
}
TEST(GuestGpuPool, RetiredProducerAndGpuResetDoNotInvalidateExportedStorage) {
  Fixture f; GpuPool pool(std::move(f.copier)); ASSERT_TRUE(pool.Configure(2, 32));
  auto first = pool.Capture(kOwner, 1, 0, f.source, 1, {}, 0); ASSERT_TRUE(first);
  base::ScopedFD retained(fcntl(pool.Handles(first->token)[0], F_DUPFD_CLOEXEC, 0));
  pool.ResetCopier(std::make_unique<FakeCopier>());
  auto next = pool.Capture(kOwner, 2, 0, f.source, 2, {}, 0); ASSERT_TRUE(next);
  EXPECT_NE(first->token, next->token);
  pool.Retire(); EXPECT_FALSE(pool.Capture(kOwner, 3, 0, f.source, 3, {}, 0));
  std::array<char, 16> actual; ASSERT_EQ(16, pread(retained.get(), actual.data(), 16, 0));
  EXPECT_EQ(0, memcmp(actual.data(), "owned-pixels-1234", 16));
}
TEST(GuestGpuPool, CopyOrSendFailuresProduceExplicitSequenceGaps) {
  Fixture f; GpuPool pool(std::move(f.copier)); ASSERT_TRUE(pool.Configure(1, 16));
  f.raw->fail = true; EXPECT_FALSE(pool.Capture(kOwner, 1, 0, f.source, 1, {}, 0));
  f.raw->fail = false; auto second = pool.Capture(kOwner, 1, 0, f.source, 2, {}, 0); ASSERT_TRUE(second);
  pool.Drop(kOwner, second->token);
  auto third = pool.Capture(kOwner, 1, 0, f.source, 3, {}, 0); ASSERT_TRUE(third);
  EXPECT_EQ(3u, third->sequence); EXPECT_EQ(2u, third->dropped);
}
class FaultCopier final : public GpuCopier {
 public:
  enum Fault { kAllocation, kCopy };
  explicit FaultCopier(Fault fault) : fault_(fault) {}
  bool Copy(const GpuSource& source, GpuAllocation* output) override {
    // The private 32x32 preflight succeeds; fail only at real-view size.
    if (source.width > 32 && fault_ == kAllocation) return false;
    base::ScopedFD owned(memfd_create("gpu-fault-test", MFD_CLOEXEC));
    const uint64_t stride = source.width * 4;
    const uint64_t bytes = stride * source.height;
    if (!owned.is_valid() || ftruncate(owned.get(), bytes)) return false;
    if (source.width > 32 && fault_ == kCopy) return false;
    output->layout = {123, kGpuArgb8888, 0, {{static_cast<uint32_t>(stride), 0, bytes}}};
    output->planes.push_back(std::move(owned));
    output->acquire.reset(eventfd(1, EFD_CLOEXEC));
    return output->acquire.is_valid();
  }
 private:
  const Fault fault_;
};
void CheckRealViewFault(FaultCopier::Fault fault) {
  auto copier = std::make_unique<FaultCopier>(fault);
  auto fd = Memory();
  ASSERT_TRUE(fd.is_valid());
  GpuSource source{32, 32, kGpuArgb8888, 0, {fd.get()}, {{128, 0, 4096}}};
  GpuAllocation preflight;
  ASSERT_TRUE(copier->Copy(source, &preflight));
  GpuPool actual(std::move(copier));
  ASSERT_TRUE(actual.Configure(1, 16384));
  source.width = source.height = 64;
  source.planes[0] = {256, 0, 16384};
  bool unavailable = false;
  EXPECT_FALSE(actual.Capture(kOwner, 1, 0, source, 1, {}, 0, &unavailable));
  EXPECT_TRUE(unavailable);
}
TEST(GuestGpuPool, RealViewAllocationFailureAfterSuccessfulPreflight) {
  CheckRealViewFault(FaultCopier::kAllocation);
}
TEST(GuestGpuPool, RealViewCopyFailureAfterSuccessfulPreflight) {
  CheckRealViewFault(FaultCopier::kCopy);
}
TEST(GuestGpuPool, ResetWithoutReplacementReportsLossAndPreservesOriginalLease) {
  Fixture f;
  GpuPool pool(std::move(f.copier));
  ASSERT_TRUE(pool.Configure(2, 32));
  auto frame = pool.Capture(kOwner, 1, 0, f.source, 1, {}, 0);
  ASSERT_TRUE(frame);
  EXPECT_FALSE(pool.ResetCopier(nullptr));
  ASSERT_EQ(2u, pool.Handles(frame->token).size());
  char actual[16];
  ASSERT_EQ(16, pread(pool.Handles(frame->token)[0], actual, sizeof(actual), 0));
  EXPECT_EQ(0, memcmp(actual, "owned-pixels-1234", 16));
  EXPECT_TRUE(pool.Release(kOwner, frame->token));
  EXPECT_FALSE(pool.Release(kOwner, frame->token));
}
TEST(GuestGpuPool, FailureFromAnOldLeaseDoesNotStopTheRecoveredCopier) {
  Fixture f;
  GpuPool pool(std::move(f.copier));
  ASSERT_TRUE(pool.Configure(2, 32));
  const auto old = pool.Capture(kOwner, 1, 0, f.source, 1, {}, 0);
  ASSERT_TRUE(old);
  pool.StopCapture();
  ASSERT_TRUE(pool.ResetCopier(std::make_unique<FakeCopier>()));
  EXPECT_TRUE(pool.FailLease(kOwner, old->token));
  EXPECT_FALSE(pool.FailLease(kOwner, old->token));
  bool unavailable = false;
  const auto recovered = pool.Capture(kOwner, 2, 0, f.source, 2, {}, 0, &unavailable);
  EXPECT_FALSE(unavailable);
  ASSERT_TRUE(recovered);
  EXPECT_GT(recovered->token, old->token);
  EXPECT_TRUE(pool.Release(kOwner, recovered->token));
  EXPECT_FALSE(pool.Release(kOwner, recovered->token));
}

TEST(GuestGpuRecoveryFault, CopyFailureCpuProgressAndGpuReturnShareCredits) {
  using Recovery = stream::GpuRecovery;
  constexpr Recovery::Service service{1, 1, true};
  constexpr Recovery::Budget budget{3, base::Minutes(5)};
  auto now = base::TimeTicks() + base::Seconds(1);
  Recovery recovery(true);
  auto referee = std::make_shared<ViewReferee>(kOwner.view);
  stream::PicturePools pictures(referee);
  // Two 16-byte pictures can be live, even though there are three slots.
  ASSERT_TRUE(pictures.Configure(3, 32));
  Fixture f;
  pictures.UseGpu(std::move(f.copier));
  bool failed = false;
  auto old = pictures.CaptureGpu(kOwner, 1, 0, f.source, 1, {}, 0, &failed);
  ASSERT_TRUE(old);
  ASSERT_FALSE(failed);
  unsigned announced = 0;
  EXPECT_TRUE(pictures.Publish(kOwner, old->token, [&] { ++announced; }));
  EXPECT_FALSE(pictures.Publish(kOwner, old->token, [&] { ++announced; }));
  base::ScopedFD original(fcntl(pictures.GpuHandles(old->token)[0], F_DUPFD_CLOEXEC, 0));
  ASSERT_TRUE(original.is_valid());
  f.raw->fail = true;
  EXPECT_FALSE(pictures.CaptureGpu(kOwner, 1, 0, f.source, 2, {}, 0, &failed));
  ASSERT_TRUE(failed);
  recovery.PictureFailed(service, budget, now);
  pictures.UseCpu();
  referee->Advance(kOwner, 2);

  constexpr char pixels[] = "cpu-frame-after!";
  auto cpu = pictures.CaptureCpu(kOwner, 2, 0, 2, 2, pixels, 3, {}, 0);
  ASSERT_TRUE(cpu);
  EXPECT_TRUE(pictures.Publish(kOwner, cpu->token, [&] { ++announced; }));
  EXPECT_TRUE(cpu->gpu.planes.empty());
  EXPECT_EQ(cpu->sequence, 3u);
  EXPECT_EQ(cpu->dropped, 1u);
  EXPECT_GT(cpu->token, old->token);
  EXPECT_FALSE(pictures.CaptureCpu(kOwner, 2, 0, 2, 2, pixels, 4, {}, 0));

  now += base::Seconds(1);
  ASSERT_TRUE(recovery.BeginRetry(service, now, true));
  pictures.UseGpu(std::make_unique<FakeCopier>());
  referee->Advance(kOwner, 3);
  EXPECT_FALSE(pictures.CaptureGpu(kOwner, 3, 0, f.source, 5, {}, 0, &failed));
  EXPECT_FALSE(failed);  // Old CPU and GPU bytes are credit, not GPU failure.
  bool current_copier = true;
  auto wrong_owner = kOwner;
  ++wrong_owner.generation;
  EXPECT_FALSE(pictures.FailGpuLease(wrong_owner, old->token, &current_copier));
  EXPECT_TRUE(pictures.FailGpuLease(kOwner, old->token, &current_copier));
  EXPECT_FALSE(current_copier);
  EXPECT_FALSE(pictures.Release(kOwner, old->token));
  auto gpu = pictures.CaptureGpu(kOwner, 3, 0, f.source, 6, {}, 0, &failed);
  ASSERT_TRUE(gpu);
  EXPECT_TRUE(pictures.Publish(kOwner, gpu->token, [&] { ++announced; }));
  EXPECT_EQ(3u, announced);
  EXPECT_FALSE(failed);
  EXPECT_FALSE(gpu->gpu.planes.empty());
  EXPECT_EQ(gpu->sequence, 6u);
  EXPECT_EQ(gpu->dropped, 3u);
  EXPECT_GT(gpu->token, cpu->token);
  recovery.GpuPicture();
  EXPECT_EQ(recovery.state(), Recovery::State::kGpu);

  std::array<char, 16> actual;
  ASSERT_EQ(16, pread(original.get(), actual.data(), actual.size(), 0));
  EXPECT_EQ(0, memcmp(actual.data(), "owned-pixels-1234", actual.size()));
  ASSERT_EQ(16, pread(pictures.CpuHandle(cpu->token), actual.data(), actual.size(), 0));
  EXPECT_EQ(0, memcmp(actual.data(), pixels, actual.size()));
  EXPECT_TRUE(pictures.Release(kOwner, cpu->token));
  EXPECT_FALSE(pictures.Release(kOwner, cpu->token));
  EXPECT_TRUE(pictures.Release(kOwner, gpu->token));
  EXPECT_FALSE(pictures.Release(kOwner, gpu->token));
}
TEST(GuestGpuRecoveryFault, RefereeRetiresProducerEligibilityWithoutReturningStorageCredit) {
  for (bool close : {false, true}) {
    auto referee = std::make_shared<ViewReferee>(kOwner.view);
    stream::PicturePools pictures(referee);
    ASSERT_TRUE(pictures.Configure(1, 16));
    constexpr char pixels[] = "cpu-frame-after!";
    auto frame = pictures.CaptureCpu(kOwner, 1, 0, 2, 2, pixels, 1, {}, 0);
    ASSERT_TRUE(frame);
    const int handle = pictures.CpuHandle(frame->token);
    if (close) referee->BeginClose();
    else referee->Advance(kOwner, 2);
    unsigned announced = 0;
    EXPECT_FALSE(pictures.Publish(kOwner, frame->token, [&] { ++announced; }));
    EXPECT_FALSE(pictures.CaptureCpu(kOwner, 2, 0, 2, 2, pixels, 2, {}, 0));
    EXPECT_EQ(handle, pictures.CpuHandle(frame->token));
    EXPECT_TRUE(pictures.Release(kOwner, frame->token));
    EXPECT_FALSE(pictures.Release(kOwner, frame->token));
    auto fresh = pictures.CaptureCpu(kOwner, 2, 0, 2, 2, pixels, 3, {}, 0);
    EXPECT_EQ(!close, fresh.has_value());
    if (fresh) pictures.Drop(kOwner, fresh->token);
    EXPECT_EQ(0u, announced);
    pictures.Retire();
  }
}
TEST(GuestGpuPool, SurfaceSequencesAreIndependentAndInvalidConfigurationRefuses) {
  Fixture f; GpuPool pool(std::move(f.copier)); EXPECT_FALSE(pool.Configure(0, 16));
  ASSERT_TRUE(pool.Configure(2, 32)); EXPECT_FALSE(pool.Configure(2, 32));
  EXPECT_FALSE(pool.Capture(kOwner, 0, 0, f.source, 1, {}, 0));
  EXPECT_FALSE(pool.Capture(kOwner, 1, 2, f.source, 1, {}, 0));
  auto main = pool.Capture(kOwner, 1, 0, f.source, 1, {}, 0);
  auto popup = pool.Capture(kOwner, 1, 1, f.source, 2, {}, 0);
  ASSERT_TRUE(main); ASSERT_TRUE(popup); EXPECT_EQ(1u, main->sequence); EXPECT_EQ(1u, popup->sequence);
}
FenceState FakeProbe(int fd) {
  pollfd p{fd, POLLIN, 0};
  if (poll(&p, 1, 0) < 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return FenceState::kError;
  return p.revents & POLLIN ? FenceState::kComplete : FenceState::kPending;
}
TEST(GuestGpuSync, RefusesArbitraryFilesAsNativeSyncFiles) {
  auto fd = Memory(); EXPECT_FALSE(IsSyncFile(fd.get())); EXPECT_FALSE(IsSyncFile(-1));
  EXPECT_EQ(FenceState::kError, ProbeSyncFile(fd.get()));
}
TEST(GuestGpuSync, ArmsMergedFenceBeforeReadingStatus) {
  // Model a callback-dependent fence array: all children have completed, but
  // the array's status doesn't advance until poll enables signaling.
  static bool armed;
  armed = false;
  const auto poll_fence = [](pollfd* descriptors, nfds_t count, int timeout) {
    EXPECT_EQ(1u, count);
    EXPECT_EQ(0, timeout);
    EXPECT_EQ(POLLIN, descriptors[0].events);
    armed = true;
    return 0;
  };
  const auto info = [](int, sync_file_info* status) {
    status->status = armed ? 1 : 0;
    return true;
  };
  EXPECT_EQ(FenceState::kComplete, internal::ProbeSyncFileWith(17, poll_fence, info));
}
TEST(GuestGpuSync, EveryConsumerFenceRetainsResourcesWithoutBlockingFinalRelease) {
  base::ScopedFD a(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), b(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  auto memory = Memory(); const int raw = memory.get();
  std::mutex mutex; std::condition_variable cv; bool done = false, success = false;
  GpuRetirements queue(FakeProbe);
  {
    std::vector<base::ScopedFD> resources, fences;
    resources.push_back(std::move(memory));
    fences.emplace_back(fcntl(a.get(), F_DUPFD_CLOEXEC, 0)); fences.emplace_back(fcntl(b.get(), F_DUPFD_CLOEXEC, 0));
    queue.Retire(std::move(resources), std::move(fences), [&](bool ok) {
      std::lock_guard lock(mutex); success = ok; done = true; cv.notify_one();
    });
    // Submission never waits for either fence.
  }
  EXPECT_NE(-1, fcntl(raw, F_GETFD));
  const uint64_t signal = 1; ASSERT_EQ(8, write(a.get(), &signal, 8));
  bool processed = false;
  std::vector<base::ScopedFD> marker;
  marker.emplace_back(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
  queue.Retire({}, std::move(marker), [&](bool ok) {
    EXPECT_TRUE(ok);
    std::lock_guard lock(mutex); processed = true; cv.notify_one();
  });
  {
    std::unique_lock lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return processed; }));
    EXPECT_FALSE(done);  // The worker passed the original lease with only a signalled.
  }
  EXPECT_NE(-1, fcntl(raw, F_GETFD)); ASSERT_EQ(8, write(b.get(), &signal, 8));
  { std::unique_lock lock(mutex); ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; })); }
  EXPECT_TRUE(success); EXPECT_EQ(-1, fcntl(raw, F_GETFD));
}
TEST(GuestGpuSync, LaterReadyLeaseIsNotBlockedByAnEarlierConsumer) {
  base::ScopedFD pending(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), ready(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
  std::mutex mutex; std::condition_variable cv; int completed = 0;
  GpuRetirements queue(FakeProbe);
  for (int fd : {pending.get(), ready.get()}) {
    std::vector<base::ScopedFD> fences; fences.emplace_back(fcntl(fd, F_DUPFD_CLOEXEC, 0));
    queue.Retire({}, std::move(fences), [&](bool ok) {
      EXPECT_TRUE(ok); std::lock_guard lock(mutex); ++completed; cv.notify_one();
    });
  }
  { std::unique_lock lock(mutex); ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return completed == 1; })); }
  const uint64_t signal = 1; ASSERT_EQ(8, write(pending.get(), &signal, 8));
  { std::unique_lock lock(mutex); ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return completed == 2; })); }
}
TEST(GuestGpuSync, FailedFenceNeverAuthorizesProducerReuse) {
  std::mutex mutex; std::condition_variable cv; bool done = false, success = true;
  GpuRetirements queue([](int) { return FenceState::kError; });
  std::vector<base::ScopedFD> fences; fences.push_back(Memory());
  queue.Retire({}, std::move(fences), [&](bool ok) {
    std::lock_guard lock(mutex); success = ok; done = true; cv.notify_one();
  });
  std::unique_lock lock(mutex); ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; }));
  EXPECT_FALSE(success);
}
TEST(GuestGpuSync, FailedConsumerDoesNotReleaseAnotherPendingConsumer) {
  base::ScopedFD pending(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  auto memory = Memory(); const int raw = memory.get();
  std::mutex mutex; std::condition_variable cv; bool done = false, success = true;
  GpuRetirements queue([](int fd) {
    char name[128]; const auto length = readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), name, sizeof(name));
    if (length > 0 && std::string(name, length).starts_with("/memfd:")) return FenceState::kError;
    return FakeProbe(fd);
  });
  std::vector<base::ScopedFD> resources, fences;
  resources.push_back(std::move(memory)); fences.push_back(Memory());
  fences.emplace_back(fcntl(pending.get(), F_DUPFD_CLOEXEC, 0));
  queue.Retire(std::move(resources), std::move(fences), [&](bool ok) {
    std::lock_guard lock(mutex); success = ok; done = true; cv.notify_one();
  });
  bool processed = false;
  std::vector<base::ScopedFD> marker;
  marker.emplace_back(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
  queue.Retire({}, std::move(marker), [&](bool ok) {
    EXPECT_TRUE(ok);
    std::lock_guard lock(mutex); processed = true; cv.notify_one();
  });
  {
    std::unique_lock lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return processed; }));
    EXPECT_FALSE(done);  // The worker saw the failure, but one consumer is still pending.
  }
  EXPECT_NE(-1, fcntl(raw, F_GETFD));
  const uint64_t signal = 1; ASSERT_EQ(8, write(pending.get(), &signal, 8));
  { std::unique_lock lock(mutex); ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; })); }
  EXPECT_FALSE(success); EXPECT_EQ(-1, fcntl(raw, F_GETFD));
}
}  // namespace
}  // namespace alloy::guest::media
