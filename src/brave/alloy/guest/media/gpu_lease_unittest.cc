// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/gpu_lease.h"
#include "brave/alloy/guest/media/gpu_pool.h"
#include "brave/alloy/guest/media/reference_readback_order.h"
#include "brave/alloy/guest/media/reference_wayland.h"
#include "cef/include/alloy/alloy_guest_session.h"
#include "cef/include/cef_api_hash.h"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <future>
#include <mutex>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>
#include "testing/gtest/include/gtest/gtest.h"
namespace alloy::guest::media {
namespace {
TEST(GuestGpuLease, FourReadbackStagingSlotsRemainReservedThroughFifoCompletion) {
  alloy::reference::ReadbackSlots slots;
  for (size_t i = 0; i < 4; ++i) {
    ASSERT_EQ(i, slots.Reserve());
  }
  EXPECT_EQ(4u, slots.InFlight());
  EXPECT_FALSE(slots.Reserve());
  EXPECT_EQ(0u, slots.ReleaseOldest());
  EXPECT_EQ(0u, slots.Reserve());
  for (size_t i = 1; i < 4; ++i) {
    EXPECT_EQ(i, slots.ReleaseOldest());
  }
  EXPECT_EQ(0u, slots.ReleaseOldest());
  EXPECT_FALSE(slots.ReleaseOldest());
}

TEST(GuestGpuLease, RefusedClickDoesNotAdvanceMarkerOrdinal) {
  alloy::reference::InteractiveClickReceipts receipts;
  // Click 1 was queued, then refused: there is no accepted receipt.
  EXPECT_EQ(0u, receipts.Lookup(1, 5).ordinal);
  receipts.Accepted(2, 5, 123);  // Receipt before Feed returns.
  EXPECT_EQ(1u, receipts.Lookup(2, 5).ordinal);
  EXPECT_EQ(123u, receipts.Lookup(2, 5).dispatch_app_us);
  EXPECT_EQ(0u, receipts.Lookup(2, 6).ordinal);
  receipts.Accepted(3, 5, 0);  // No clock mapping, but still a local marker.
  EXPECT_EQ(2u, receipts.Lookup(3, 5).ordinal);
  receipts.Accepted(4, 6, 456);
  EXPECT_EQ(1u, receipts.Lookup(4, 6).ordinal);
}
GpuAllocation FakeStorage() {
  GpuAllocation a;
  a.layout = {123, kGpuArgb8888, 0, {{8, 0, 16}}};
  base::ScopedFD fd(memfd_create("gpu-lease-test-double", MFD_CLOEXEC));
  EXPECT_EQ(0, ftruncate(fd.get(), 16)); EXPECT_EQ(16, pwrite(fd.get(), "owned-pixels-1234", 16, 0));
  a.planes.push_back(std::move(fd)); a.acquire.reset(eventfd(1, EFD_CLOEXEC)); return a;
}
stream::FrameInfo Info(const GpuAllocation& a) {
  stream::FrameInfo info;
  info.owner = {1, 2, 3, 4}; info.token = 1; info.generation = 7; info.sequence = 8;
  info.width = info.height = 2; info.bytes = 16; info.gpu = a.layout; return info;
}
TEST(GuestGpuLease, IndependentFrameAndNativeConsumerReferencesRetireExactlyOnce) {
  auto a = FakeStorage(); auto info = Info(a); int released = 0;
  auto frame = MakeValidatedGpuFrame(info, std::move(a), std::make_shared<GpuRetirements>(), [&] { ++released; });
  auto recorder = frame;
  auto presentation_buffer = frame->GetGpuBuffer();
  EXPECT_EQ(2, frame->GetWidth()); EXPECT_EQ(7u, frame->GetGeneration());
  EXPECT_EQ(0u, frame->GetStride()); EXPECT_EQ(0u, frame->ReadPixels(nullptr, 0, 0));
  frame = nullptr; EXPECT_EQ(0, released);
  recorder = nullptr; EXPECT_EQ(0, released);
  base::ScopedFD fd(presentation_buffer->CopyPlaneHandle(0)); ASSERT_TRUE(fd.is_valid());
  EXPECT_TRUE(fcntl(fd.get(), F_GETFD) & FD_CLOEXEC);
  EXPECT_EQ(-1, presentation_buffer->CopyPlaneHandle(1));
  EXPECT_EQ(8u, presentation_buffer->GetPlaneStride(0));
  EXPECT_EQ(kGpuArgb8888, presentation_buffer->GetDrmFormat());
  EXPECT_FALSE(presentation_buffer->AddReleaseFence(fd.get()));
  EXPECT_FALSE(presentation_buffer->AddReleaseFence(-1));
  presentation_buffer = nullptr; EXPECT_EQ(1, released);
  std::array<char, 16> pixels; ASSERT_EQ(16, pread(fd.get(), pixels.data(), 16, 0));
  EXPECT_EQ(0, memcmp(pixels.data(), "owned-pixels-1234", 16));
}
TEST(GuestGpuLease, IngressRefusesMemfdOrEventfdMasqueradingAsNativeGpuResources) {
  auto a = FakeStorage(); auto info = Info(a); int released = 0;
  auto handles = std::move(a.planes); handles.push_back(std::move(a.acquire));
  EXPECT_EQ(nullptr, ImportGpuFrame(info, std::move(handles), std::make_shared<GpuRetirements>(), [&] { ++released; }));
  EXPECT_EQ(1, released);
}
TEST(GuestGpuLease, MissingDescriptorsAndMalformedMetadataReleaseOnlyTheOriginalToken) {
  auto a = FakeStorage(); auto info = Info(a); int released = 0;
  EXPECT_EQ(nullptr, ImportGpuFrame(info, {}, std::make_shared<GpuRetirements>(), [&] { ++released; }));
  info.gpu.planes[0].offset = UINT64_MAX;
  EXPECT_EQ(nullptr, ImportGpuFrame(info, {}, std::make_shared<GpuRetirements>(), [&] { ++released; }));
  EXPECT_EQ(2, released);
}
TEST(GuestGpuLease, RetainedNativeBufferDoesNotDependOnParentFrameOrSessionLifetime) {
  auto storage = FakeStorage(); auto info = Info(storage); int released = 0;
  base::ScopedFD original(fcntl(storage.planes[0].get(), F_DUPFD_CLOEXEC, 0));
  auto retirements = std::make_shared<GpuRetirements>();
  auto frame = MakeValidatedGpuFrame(info, std::move(storage), retirements, [&] { ++released; });
  auto buffer = frame->GetGpuBuffer();
  frame = nullptr; retirements.reset(); original.reset();
  base::ScopedFD plane(buffer->CopyPlaneHandle(0)), fence(buffer->CopyAcquireFence());
  EXPECT_EQ(123u, buffer->GetAdapterDevice()); EXPECT_TRUE(plane.is_valid()); EXPECT_TRUE(fence.is_valid());
  EXPECT_TRUE(fcntl(fence.get(), F_GETFD) & FD_CLOEXEC);
  EXPECT_EQ(0, released);
  std::array<char, 16> pixels; ASSERT_EQ(16, pread(plane.get(), pixels.data(), 16, 0));
  EXPECT_EQ(0, memcmp(pixels.data(), "owned-pixels-1234", 16));
  buffer = nullptr; EXPECT_EQ(1, released);
}
TEST(GuestGpuSettings, ExplicitAdapterWithoutDisplayAndUnchangedProtection) {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0); ASSERT_NE(nullptr, hash);
  auto settings = AlloyCreateGuestGpuSettings("memory", "keep", "data-writes-denied", false, "",
      "/dev/dri/renderD128", "", true);
  ASSERT_NE(nullptr, settings); EXPECT_TRUE(settings->UsesGpuFrames());
  EXPECT_EQ("data-writes-denied", settings->GetRequiredProtection().ToString());
  EXPECT_FALSE(settings->AllowsDevelopmentalUnavailable());
  EXPECT_EQ("/dev/dri/renderD128", settings->GetGpuAdapter().ToString());
  EXPECT_EQ(nullptr, AlloyCreateGuestGpuSettings("memory", "keep", "data-writes-denied", false, "", "", "/run/wayland", true));
  auto legacy = AlloyCreateGuestGpuSettings("memory", "keep", "data-writes-denied", false, "",
      "/dev/dri/renderD128", "/run/user/1000/alloy-private-wayland", true);
  ASSERT_NE(nullptr, legacy);
  EXPECT_TRUE(legacy->UsesGpuFrames());
  EXPECT_EQ(settings->GetGpuAdapter().ToString(), legacy->GetGpuAdapter().ToString());
  EXPECT_EQ(nullptr, AlloyCreateGuestGpuSettings("memory", "keep", "data-writes-denied", false, "", "/dev/dri/card0", "/run/wayland", true));
  auto cpu = AlloyCreateGuestSettings("memory", "keep", "data-writes-denied", false, "");
  ASSERT_NE(nullptr, cpu); EXPECT_TRUE(cpu->GetGpuAdapter().empty()); EXPECT_FALSE(cpu->UsesGpuFrames());
}
TEST(GuestGpuNative, InvalidOrMissingRenderNodesCannotSelectAnotherDevice) {
  EXPECT_EQ(nullptr, CreateNativeGpuCopier(""));
  EXPECT_EQ(nullptr, CreateNativeGpuCopier("/dev/null"));
  EXPECT_EQ(nullptr, CreateNativeGpuCopier("/dev/dri/renderD99999999"));
}
TEST(GuestGpuLease, BothConsumerFencesGateTheOriginalReleaseAfterFinalReference) {
  auto storage = FakeStorage(); const auto info = Info(storage);
  const int owned = storage.planes[0].get();
  base::ScopedFD a(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), b(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  std::mutex mutex; std::condition_variable cv; int released = 0;
  auto retirements = std::make_shared<GpuRetirements>([](int fd) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 && (p.revents & POLLIN) ? FenceState::kComplete : FenceState::kPending;
  });
  auto frame = MakeValidatedGpuFrame(info, std::move(storage), retirements, [&] {
    std::lock_guard lock(mutex); ++released; cv.notify_one();
  }, [](int) { return true; });  // Internal fake fence ingress; public ingress still requires sync_file.
  auto display = frame->GetGpuBuffer(), recorder = frame->GetGpuBuffer();
  ASSERT_TRUE(display->AddReleaseFence(a.get())); ASSERT_TRUE(recorder->AddReleaseFence(b.get()));
  frame = nullptr; display = nullptr;
  const uint64_t signal = 1; ASSERT_EQ(8, write(a.get(), &signal, 8));
  recorder = nullptr;
  bool processed = false;
  std::vector<base::ScopedFD> marker;
  marker.emplace_back(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
  retirements->Retire({}, std::move(marker), [&](bool ok) {
    EXPECT_TRUE(ok);
    std::lock_guard lock(mutex); processed = true; cv.notify_one();
  });
  {
    std::unique_lock lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return processed; }));
    EXPECT_EQ(0, released);  // The original lease was processed before this marker.
  }
  EXPECT_NE(-1, fcntl(owned, F_GETFD));
  ASSERT_EQ(8, write(b.get(), &signal, 8));
  { std::unique_lock lock(mutex); ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return released; })); EXPECT_EQ(1, released); }
  EXPECT_EQ(-1, fcntl(owned, F_GETFD));
}

TEST(GuestGpuLease, ErrorSettlesFailedOnlyAfterEveryFenceEnded) {
  auto storage = FakeStorage();
  auto info = Info(storage);
  const int owned = storage.planes[0].get();
  base::ScopedFD broken(eventfd(1, EFD_CLOEXEC)), pending(eventfd(0, EFD_CLOEXEC));
  struct Result { std::mutex mutex; std::condition_variable cv; int releases = 0, failures = 0; };
  auto result = std::make_shared<Result>();
  auto retirements = std::make_shared<GpuRetirements>([](int fd) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 ? FenceState::kError : FenceState::kPending;
  });
  auto frame = MakeValidatedGpuFrame(info, std::move(storage), retirements, [result] {
    std::lock_guard lock(result->mutex); ++result->releases; result->cv.notify_one();
  }, [](int) { return true; }, [result] {
    std::lock_guard lock(result->mutex); ++result->failures; result->cv.notify_one();
  });
  ASSERT_TRUE(frame->GetGpuBuffer()->AddReleaseFence(broken.get()));
  ASSERT_TRUE(frame->GetGpuBuffer()->AddReleaseFence(pending.get()));
  frame = nullptr;
  auto processed = std::make_shared<std::promise<void>>();
  std::vector<base::ScopedFD> marker;
  marker.emplace_back(eventfd(1, EFD_CLOEXEC));
  retirements->Retire({}, std::move(marker), [processed](bool) { processed->set_value(); });
  ASSERT_EQ(std::future_status::ready, processed->get_future().wait_for(std::chrono::seconds(5)));
  {
    std::lock_guard lock(result->mutex);
    EXPECT_EQ(0, result->releases);
    EXPECT_EQ(0, result->failures);  // The original lease was processed before this marker.
    EXPECT_NE(-1, fcntl(owned, F_GETFD));
  }
  const uint64_t signal = 1;
  ASSERT_EQ(8, write(pending.get(), &signal, 8));
  std::unique_lock lock(result->mutex);
  ASSERT_TRUE(result->cv.wait_for(lock, std::chrono::seconds(5), [&] { return result->failures; }));
  EXPECT_EQ(0, result->releases);
  EXPECT_EQ(1, result->failures);
  EXPECT_EQ(-1, fcntl(owned, F_GETFD));
}

TEST(GuestGpuLease, WaylandRegistrationFailureRetiresCreditOnlyAtSessionClose) {
  struct Copier final : GpuCopier {
    bool Copy(const GpuSource&, GpuAllocation* result) override {
      *result = FakeStorage();
      return true;
    }
  };
  GpuPool pool(std::make_unique<Copier>());
  ASSERT_TRUE(pool.Configure(1, 16));
  auto source = FakeStorage();
  const GpuSource picture{2, 2, kGpuArgb8888, 0, {source.planes[0].get()}, {{8, 0, 16}}};
  const auto info = pool.Capture({1, 2, 3, 4}, 1, 0, picture, 100, 90, 0);
  ASSERT_TRUE(info);
  auto producer_handles = pool.Handles(info->token);
  ASSERT_EQ(2u, producer_handles.size());
  GpuAllocation imported;
  imported.layout = info->gpu;
  imported.planes.emplace_back(fcntl(producer_handles[0], F_DUPFD_CLOEXEC, 0));
  imported.acquire.reset(fcntl(producer_handles[1], F_DUPFD_CLOEXEC, 0));
  ASSERT_TRUE(imported.planes[0].is_valid() && imported.acquire.is_valid());
  auto retirements = std::make_shared<GpuRetirements>();
  int gpu_completions = 0, failed_drops = 0;
  auto frame = MakeValidatedGpuFrame(*info, std::move(imported), retirements, [&] {
    ++gpu_completions;
    EXPECT_TRUE(pool.Release(info->owner, info->token));
  }, IsSyncFile, [&] {
    ++failed_drops;
    EXPECT_EQ(0u, pool.held_slots());
    EXPECT_FALSE(pool.Release(info->owner, info->token));
  });
  auto native = std::make_shared<alloy::reference::WindowGpuPicture>();
  native->release = [lease = frame->GetGpuBuffer()](int fd) { return lease->AddReleaseFence(fd); };
  frame = nullptr;
  std::shared_ptr<const alloy::reference::WindowGpuPicture> window_buffer = std::move(native);
  const std::weak_ptr held(window_buffer);
  base::ScopedFD rejected(eventfd(0, EFD_CLOEXEC));
  ASSERT_TRUE(rejected.is_valid());
  int attempts = 0;
  const auto register_fences = [&] {
    ++attempts;
    return window_buffer->release(rejected.get());
  };
  EXPECT_FALSE(register_fences());  // wl_buffer.release
  alloy::reference::WindowGpuRetirements window;
  window.RetireImportedGpu(window_buffer, register_fences);  // buffer teardown
  EXPECT_EQ(2, attempts);
  EXPECT_FALSE(window_buffer);
  EXPECT_FALSE(held.expired());
  EXPECT_EQ(1u, pool.held_slots());
  EXPECT_EQ(0, gpu_completions);

  // Producer close retires the original credit; OnClosed follows the stop of
  // SDK retirement. Dropping the import then cannot masquerade as completion.
  pool.Retire();
  retirements->Stop();
  window.OnSessionClosed();
  window.OnSessionClosed();
  EXPECT_TRUE(held.expired());
  EXPECT_EQ(0u, pool.held_slots());
  EXPECT_EQ(1, failed_drops);
  EXPECT_EQ(0, gpu_completions);
  EXPECT_EQ(2, attempts);
}

TEST(GuestGpuLease, ClosingRetirementOwnerSettlesIndefinitelyPendingFence) {
  auto storage = FakeStorage();
  auto info = Info(storage);
  const int owned = storage.planes[0].get();
  base::ScopedFD pending(eventfd(0, EFD_CLOEXEC));
  auto result = std::make_shared<std::promise<bool>>();
  auto observed = result->get_future();
  auto retirements = std::make_shared<GpuRetirements>([](int fd) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, 0) == 1 ? FenceState::kError : FenceState::kPending;
  });
  auto frame = MakeValidatedGpuFrame(info, std::move(storage), retirements,
      [result] { result->set_value(true); }, [](int) { return true; },
      [result] { result->set_value(false); });
  ASSERT_TRUE(frame->GetGpuBuffer()->AddReleaseFence(pending.get()));
  frame = nullptr;
  retirements.reset();
  if (observed.wait_for(std::chrono::seconds(1)) == std::future_status::ready) {
    EXPECT_FALSE(observed.get());
    EXPECT_EQ(-1, fcntl(owned, F_GETFD));
  } else {
    ADD_FAILURE() << "shutdown did not settle the pending lease";
    const uint64_t signal = 1;
    EXPECT_EQ(8, write(pending.get(), &signal, 8));
  }
}
}  // namespace
}  // namespace alloy::guest::media
