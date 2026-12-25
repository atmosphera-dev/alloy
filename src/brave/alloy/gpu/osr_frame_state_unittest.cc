// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/gpu/osr_frame_state.h"

#include <array>
#include <cstring>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::gpu {
namespace {

constexpr GpuRecovery::Service kHw1{1, 1, true};
constexpr GpuRecovery::Service kHw2{2, 1, true};
constexpr GpuRecovery::Budget kBudget{3, base::Minutes(5)};

GpuAllocation MakeGpuAllocation(uint32_t bytes, uint32_t stride) {
  GpuAllocation a;
  a.layout = {456, kGpuArgb8888, 0, {{stride, 0, bytes}}};
  base::ScopedFD fd(memfd_create("osr-state-gpu", MFD_CLOEXEC));
  EXPECT_EQ(0, ftruncate(fd.get(), bytes));
  a.planes.push_back(std::move(fd));
  a.acquire.reset(eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK));
  return a;
}

class FakeCopier final : public GpuCopier {
 public:
  bool Copy(const GpuSource& source, GpuAllocation* output) override {
    ++calls;
    if (fail) return false;
    const uint32_t stride = static_cast<uint32_t>(source.width * 4);
    const uint32_t bytes = stride * static_cast<uint32_t>(source.height);
    *output = MakeGpuAllocation(bytes, stride);
    return output->planes[0].is_valid() && output->acquire.is_valid();
  }
  bool fail = false;
  int calls = 0;
};

struct ModeEvent {
  OsrGpuMode mode;
  std::string reason;
};

TEST(OsrFrameState, ValidatesBindingLimits) {
  EXPECT_FALSE(ValidateOsrBindingLimits(0, kMinOsrByteBudget));
  EXPECT_FALSE(ValidateOsrBindingLimits(1, kMinOsrByteBudget));
  EXPECT_TRUE(ValidateOsrBindingLimits(2, kMinOsrByteBudget));
  EXPECT_TRUE(ValidateOsrBindingLimits(64, kMinOsrByteBudget));
  EXPECT_FALSE(ValidateOsrBindingLimits(65, kMinOsrByteBudget));
  EXPECT_FALSE(ValidateOsrBindingLimits(2, kMinOsrByteBudget - 1));
  EXPECT_TRUE(ValidateOsrBindingLimits(4, 16u * 1024u * 1024u));
}

TEST(OsrFrameState, EnforcesSlotAndByteBudgetAcrossViewAndPopup) {
  auto copier = std::make_unique<FakeCopier>();
  OsrFramePool pool;
  ASSERT_TRUE(pool.Configure(2, 32));
  pool.ResetCopier(std::move(copier));

  base::ScopedFD src_fd(memfd_create("osr-src", MFD_CLOEXEC));
  ASSERT_EQ(0, ftruncate(src_fd.get(), 16));
  const GpuSource view_src{2, 2, kGpuArgb8888, 0, {src_fd.get()}, {{8, 0, 16}}};
  const GpuSource popup_src{2, 2, kGpuArgb8888, 0, {src_fd.get()}, {{8, 0, 16}}};

  bool unavailable = false;
  auto view1 = pool.CaptureGpu(0, view_src, 100, &unavailable);
  ASSERT_TRUE(view1);
  EXPECT_FALSE(unavailable);
  EXPECT_EQ(0u, view1->meta.surface);
  EXPECT_EQ(1u, view1->meta.sequence);
  EXPECT_EQ(0u, view1->meta.dropped);
  EXPECT_EQ(0u, view1->meta.stride);
  EXPECT_EQ(16u, view1->meta.byte_size);

  auto popup1 = pool.CaptureGpu(1, popup_src, 101, &unavailable);
  ASSERT_TRUE(popup1);
  EXPECT_FALSE(unavailable);
  EXPECT_EQ(1u, popup1->meta.surface);
  EXPECT_EQ(1u, popup1->meta.sequence);
  EXPECT_EQ(0u, popup1->meta.dropped);
  EXPECT_EQ(2u, pool.held_slots());
  EXPECT_EQ(32u, pool.held_bytes());

  // Budget/slots full: drop without marking GPU unavailable.
  EXPECT_FALSE(pool.CaptureGpu(0, view_src, 102, &unavailable));
  EXPECT_FALSE(unavailable);
  EXPECT_FALSE(pool.CaptureGpu(1, popup_src, 103, &unavailable));
  EXPECT_FALSE(unavailable);
  EXPECT_EQ(1u, pool.dropped_count(0));
  EXPECT_EQ(1u, pool.dropped_count(1));

  // Release view slot only; popup slot remains charged.
  EXPECT_TRUE(pool.Release(view1->ticket.token));
  EXPECT_FALSE(pool.Release(view1->ticket.token));
  EXPECT_EQ(1u, pool.held_slots());
  EXPECT_EQ(16u, pool.held_bytes());

  // CPU capture shares the same slot/byte pool and sequence counters.
  const std::array<uint8_t, 16> pixels = {1, 2, 3, 4};
  bool cpu_progress = false;
  auto view_cpu = pool.CaptureCpu(0, 2, 2, pixels.data(), true, 104,
                                  &cpu_progress);
  ASSERT_TRUE(view_cpu);
  EXPECT_TRUE(cpu_progress);
  EXPECT_EQ(0u, view_cpu->meta.surface);
  EXPECT_EQ(3u, view_cpu->meta.sequence);
  EXPECT_EQ(1u, view_cpu->meta.dropped);
  EXPECT_EQ(8u, view_cpu->meta.stride);
  EXPECT_EQ(16u, view_cpu->meta.byte_size);
  EXPECT_EQ(2u, pool.held_slots());
  EXPECT_EQ(32u, pool.held_bytes());

  // Zero-timestamp frame with source time present does not count as progress.
  EXPECT_TRUE(pool.Release(view_cpu->ticket.token));
  auto blank_cpu = pool.CaptureCpu(0, 2, 2, pixels.data(), true, 0,
                                   &cpu_progress);
  ASSERT_TRUE(blank_cpu);
  EXPECT_FALSE(cpu_progress);
}

TEST(OsrFrameState, StartupCpuOnlyEmitsOnceWithReason) {
  std::vector<ModeEvent> modes;
  std::vector<bool> shared_toggles;
  OsrFrameSession session(
      "/dev/dri/renderD128", false, "missing-headless-render-node", kHw1,
      nullptr,
      [](const std::string&) -> std::unique_ptr<GpuCopier> {
        return std::make_unique<FakeCopier>();
      },
      [&](OsrGpuMode mode, const std::string& reason) {
        modes.push_back({mode, reason});
      },
      [&](bool enabled) { shared_toggles.push_back(enabled); });
  ASSERT_TRUE(session.Configure(4, 64));
  session.EmitInitialModeIfCpuOnly();
  session.EmitInitialModeIfCpuOnly();
  ASSERT_EQ(1u, modes.size());
  EXPECT_EQ(OsrGpuMode::kCpuOnly, modes[0].mode);
  EXPECT_EQ("missing-headless-render-node", modes[0].reason);
  EXPECT_TRUE(shared_toggles.empty());

  const std::array<uint8_t, 16> pixels = {};
  auto cpu = session.OnCpuPaint(0, 2, 2, pixels.data(), false, 0);
  ASSERT_TRUE(cpu);
  EXPECT_EQ(OsrGpuMode::kCpuOnly, session.mode());
  EXPECT_FALSE(session.wants_gpu());
}

TEST(OsrFrameState, CrashFallsBackToCpuAndRecoversOnReplacementService) {
  std::vector<ModeEvent> modes;
  std::vector<bool> shared_toggles;
  int created_copiers = 0;
  OsrFrameSession session(
      "/dev/dri/renderD128", true, "", kHw1, std::make_unique<FakeCopier>(),
      [&](const std::string&) -> std::unique_ptr<GpuCopier> {
        ++created_copiers;
        return std::make_unique<FakeCopier>();
      },
      [&](OsrGpuMode mode, const std::string& reason) {
        modes.push_back({mode, reason});
      },
      [&](bool enabled) { shared_toggles.push_back(enabled); });
  ASSERT_TRUE(session.Configure(4, 64));

  const base::TimeTicks start = base::TimeTicks() + base::Seconds(1);
  session.HandleGpuCrash(kHw1, kBudget, start);
  EXPECT_EQ(OsrGpuMode::kCpuFallback, session.mode());
  ASSERT_EQ(1u, modes.size());
  EXPECT_EQ(OsrGpuMode::kCpuFallback, modes[0].mode);
  EXPECT_EQ("gpu-process-crashed", modes[0].reason);
  ASSERT_EQ(1u, shared_toggles.size());
  EXPECT_FALSE(shared_toggles[0]);

  // Without CPU progress, retry does not begin.
  session.PollRecovery(kHw2, kBudget, start + base::Milliseconds(100));
  EXPECT_EQ(0, created_copiers);

  // Deliver a CPU frame to satisfy progress.
  const std::array<uint8_t, 16> pixels = {};
  auto cpu = session.OnCpuPaint(0, 2, 2, pixels.data(), false, 0);
  ASSERT_TRUE(cpu);
  EXPECT_TRUE(session.cpu_progress());

  // Replacement healthy service triggers retry.
  session.PollRecovery(kHw2, kBudget, start + base::Milliseconds(100));
  EXPECT_EQ(1, created_copiers);
  ASSERT_EQ(2u, shared_toggles.size());
  EXPECT_TRUE(shared_toggles[1]);
  // Mode stays CPU_FALLBACK until first recovered GPU frame arrives.
  EXPECT_EQ(OsrGpuMode::kCpuFallback, session.mode());

  base::ScopedFD src_fd(memfd_create("osr-recover-src", MFD_CLOEXEC));
  ASSERT_EQ(0, ftruncate(src_fd.get(), 16));
  const GpuSource src{2, 2, kGpuArgb8888, 0, {src_fd.get()}, {{8, 0, 16}}};
  auto gpu = session.OnGpuPaint(0, src, 200, kHw2, kBudget,
                                start + base::Milliseconds(120));
  ASSERT_TRUE(gpu);
  EXPECT_EQ(OsrGpuMode::kGpu, session.mode());
  ASSERT_EQ(2u, modes.size());
  EXPECT_EQ(OsrGpuMode::kGpu, modes[1].mode);
  EXPECT_TRUE(modes[1].reason.empty());
}

TEST(OsrFrameState, CopyFailuresBackoffAndExhaustToCpuOnly) {
  auto initial = std::make_unique<FakeCopier>();
  initial->fail = true;
  std::vector<ModeEvent> modes;
  std::vector<bool> shared_toggles;
  OsrFrameSession session(
      "/dev/dri/renderD128", true, "", kHw1, std::move(initial),
      [](const std::string&) -> std::unique_ptr<GpuCopier> {
        auto c = std::make_unique<FakeCopier>();
        c->fail = true;
        return c;
      },
      [&](OsrGpuMode mode, const std::string& reason) {
        modes.push_back({mode, reason});
      },
      [&](bool enabled) { shared_toggles.push_back(enabled); });
  ASSERT_TRUE(session.Configure(4, 64));

  base::ScopedFD src_fd(memfd_create("osr-fail-src", MFD_CLOEXEC));
  ASSERT_EQ(0, ftruncate(src_fd.get(), 16));
  const GpuSource src{2, 2, kGpuArgb8888, 0, {src_fd.get()}, {{8, 0, 16}}};
  const std::array<uint8_t, 16> pixels = {};
  base::TimeTicks now = base::TimeTicks() + base::Seconds(1);

  for (int i = 0; i < kBudget.limit; ++i) {
    EXPECT_FALSE(session.OnGpuPaint(0, src, 100 + i, kHw1, kBudget, now));
    if (i + 1 == kBudget.limit) {
      break;
    }
    EXPECT_EQ(OsrGpuMode::kCpuFallback, session.mode());
    ASSERT_TRUE(session.OnCpuPaint(0, 2, 2, pixels.data(), false, 0));
    const int delay_ms = 100 * (1 << i);
    session.PollRecovery(kHw1, kBudget,
                         now + base::Milliseconds(delay_ms - 1));
    EXPECT_FALSE(session.wants_gpu());
    now += base::Milliseconds(delay_ms);
    session.PollRecovery(kHw1, kBudget, now);
    EXPECT_TRUE(session.wants_gpu());
  }

  EXPECT_EQ(OsrGpuMode::kCpuOnly, session.mode());
  EXPECT_FALSE(session.wants_gpu());
  ASSERT_FALSE(modes.empty());
  EXPECT_EQ(OsrGpuMode::kCpuOnly, modes.back().mode);
  EXPECT_EQ("gpu-copy-failed", modes.back().reason);

  // Stale failure after exhaustion does not emit duplicates or retry.
  const size_t mode_count = modes.size();
  session.HandleCaptureFailure(kHw2, kBudget, now + base::Hours(1), "stale");
  session.PollRecovery(kHw2, kBudget, now + base::Hours(1));
  EXPECT_EQ(mode_count, modes.size());
  EXPECT_FALSE(session.wants_gpu());

  // Retire prevents further captures.
  session.Retire();
  EXPECT_FALSE(session.OnCpuPaint(0, 2, 2, pixels.data(), false, 0));
}

TEST(OsrFrameState, FailLeaseOnlyResetsCurrentEpochAndStaleFailureKeepsProgress) {
  OsrFramePool pool;
  ASSERT_TRUE(pool.Configure(2, 64));
  pool.ResetCopier(std::make_unique<FakeCopier>());

  base::ScopedFD src_fd(memfd_create("osr-epoch-src", MFD_CLOEXEC));
  ASSERT_EQ(0, ftruncate(src_fd.get(), 16));
  const GpuSource src{2, 2, kGpuArgb8888, 0, {src_fd.get()}, {{8, 0, 16}}};

  bool unavailable = false;
  auto old_frame = pool.CaptureGpu(0, src, 1, &unavailable);
  ASSERT_TRUE(old_frame);
  pool.ResetCopier(std::make_unique<FakeCopier>());
  auto new_frame = pool.CaptureGpu(0, src, 2, &unavailable);
  ASSERT_TRUE(new_frame);

  bool current = true;
  uint64_t failed_epoch = 999;
  EXPECT_FALSE(pool.FailLease(99999, &current, &failed_epoch));
  EXPECT_FALSE(current);
  EXPECT_EQ(0u, failed_epoch);

  EXPECT_TRUE(pool.FailLease(old_frame->ticket.token, &current, &failed_epoch));
  EXPECT_FALSE(current);
  EXPECT_EQ(old_frame->ticket.epoch, failed_epoch);
  EXPECT_TRUE(pool.HasCopier());
  EXPECT_EQ(1u, pool.held_slots());

  EXPECT_TRUE(pool.FailLease(new_frame->ticket.token, &current, &failed_epoch));
  EXPECT_TRUE(current);
  EXPECT_EQ(new_frame->ticket.epoch, failed_epoch);
  EXPECT_FALSE(pool.HasCopier());
  EXPECT_EQ(0u, pool.held_slots());

  OsrFrameSession session(
      "/dev/dri/renderD128", true, "", kHw1, std::make_unique<FakeCopier>(),
      [](const std::string&) -> std::unique_ptr<GpuCopier> {
        return std::make_unique<FakeCopier>();
      },
      [](OsrGpuMode, const std::string&) {}, [](bool) {});
  ASSERT_TRUE(session.Configure(2, 64));
  const base::TimeTicks start = base::TimeTicks() + base::Seconds(1);
  session.HandleGpuCrash(kHw1, kBudget, start);
  const std::array<uint8_t, 16> pixels = {};
  ASSERT_TRUE(session.OnCpuPaint(0, 2, 2, pixels.data(), false, 0));
  EXPECT_TRUE(session.cpu_progress());
  session.HandleCaptureFailure(kHw1, kBudget, start + base::Milliseconds(10),
                               "stale-on-stopped");
  EXPECT_TRUE(session.cpu_progress());

  // Late UI-thread lease failure from an earlier copier epoch must not reset
  // a recovered replacement copier.
  session.PollRecovery(kHw2, kBudget, start + base::Milliseconds(100));
  ASSERT_TRUE(session.wants_gpu());
  ASSERT_TRUE(session.OnGpuPaint(0, src, 3, kHw2, kBudget,
                                 start + base::Milliseconds(120)));
  EXPECT_EQ(OsrGpuMode::kGpu, session.mode());
  EXPECT_FALSE(session.HandleLeaseFailure(old_frame->ticket.epoch, kHw2,
                                          kBudget,
                                          start + base::Milliseconds(130),
                                          "gpu-release-fence-failed"));
  EXPECT_EQ(OsrGpuMode::kGpu, session.mode());
  EXPECT_TRUE(session.pool().HasCopier());
  EXPECT_TRUE(session.HandleLeaseFailure(session.pool().copier_epoch(), kHw2,
                                         kBudget,
                                         start + base::Milliseconds(140),
                                         "gpu-release-fence-failed"));
  EXPECT_EQ(OsrGpuMode::kCpuFallback, session.mode());
  EXPECT_FALSE(session.pool().HasCopier());
}

TEST(OsrFrameState, StaleCrashFromReplacedHostDoesNotResetRecoveredGpu) {
  std::vector<ModeEvent> modes;
  OsrFrameSession session(
      "/dev/dri/renderD128", true, "", kHw1, std::make_unique<FakeCopier>(),
      [](const std::string&) -> std::unique_ptr<GpuCopier> {
        return std::make_unique<FakeCopier>();
      },
      [&](OsrGpuMode mode, const std::string& reason) {
        modes.push_back({mode, reason});
      },
      [](bool) {});
  ASSERT_TRUE(session.Configure(4, 64));

  base::ScopedFD src_fd(memfd_create("osr-stale-crash", MFD_CLOEXEC));
  ASSERT_EQ(0, ftruncate(src_fd.get(), 16));
  const GpuSource src{2, 2, kGpuArgb8888, 0, {src_fd.get()}, {{8, 0, 16}}};
  const base::TimeTicks now = base::TimeTicks() + base::Seconds(1);

  ASSERT_TRUE(session.OnGpuPaint(0, src, 10, kHw2, kBudget, now));
  EXPECT_EQ(OsrGpuMode::kGpu, session.mode());
  session.HandleGpuCrash(kHw1, kBudget, now + base::Milliseconds(10));
  EXPECT_EQ(OsrGpuMode::kGpu, session.mode());
  EXPECT_TRUE(session.pool().HasCopier());
  EXPECT_TRUE(modes.empty());

  session.HandleGpuCrash(kHw2, kBudget, now + base::Milliseconds(20));
  EXPECT_EQ(OsrGpuMode::kCpuFallback, session.mode());
  EXPECT_FALSE(session.pool().HasCopier());
  ASSERT_EQ(1u, modes.size());
}

}  // namespace
}  // namespace alloy::gpu
