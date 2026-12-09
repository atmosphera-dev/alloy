// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/gpu_types.h"
#include "brave/alloy/guest/media/gpu_copy_drain.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "testing/gtest/include/gtest/gtest.h"

struct gbm_device;

namespace {
struct Observation {
  int calls = 0;
  int fd = -1;
  int status_flags = -1;
  int descriptor_flags = -1;
  int stat_result = -1;
  struct stat device = {};
};

thread_local Observation* observation = nullptr;

gbm_device* FailCreateDevice(int fd) {
  ++observation->calls;
  observation->fd = fd;
  observation->status_flags = fcntl(fd, F_GETFL);
  observation->descriptor_flags = fcntl(fd, F_GETFD);
  observation->stat_result = fstat(fd, &observation->device);
  errno = ENOMEM;
  return nullptr;
}
}  // namespace

// Only references linked into the unit-test binary are wrapped. Leave all
// other symbol lookup real, including libgbm presence and symbol availability.
extern "C" void* __real_dlsym(void* handle, const char* symbol);
extern "C" void* __wrap_dlsym(void* handle, const char* symbol) {
  auto* real = __real_dlsym(handle, symbol);
  if (real && observation && strcmp(symbol, "gbm_create_device") == 0)
    return reinterpret_cast<void*>(&FailCreateDevice);
  return real;
}

namespace alloy::guest::media {
namespace {
TEST(GuestGpuNativeFault, ExplicitAndCleanupDrainFinishOnlyOnce) {
  GpuCopyDrain copy;
  int finishes = 0;
  const auto finish = [&] { ++finishes; };
  copy.Drain(finish);
  EXPECT_EQ(1, finishes);
  copy.Drain(finish);
  EXPECT_EQ(1, finishes);

  GpuCopyDrain early_exit;
  early_exit.Drain(finish);
  EXPECT_EQ(2, finishes);
}

TEST(GuestGpuNativeFault, AllocatorReceivesExactOpenRenderDeviceBeforeFailure) {
  const char* path = std::getenv("ALLOY_TEST_RENDER_NODE");
  if (!path) GTEST_SKIP() << "Set ALLOY_TEST_RENDER_NODE to an accessible render device.";

  struct stat selected = {};
  ASSERT_EQ(0, lstat(path, &selected));
  ASSERT_TRUE(S_ISCHR(selected.st_mode));
  ASSERT_EQ(226u, major(selected.st_rdev));
  ASSERT_GE(minor(selected.st_rdev), 128u);
  ASSERT_LE(minor(selected.st_rdev), 255u);

  Observation missing;
  observation = &missing;
  const bool missing_ready = ProbeNativeGpuCopier("/dev/null");
  observation = nullptr;
  EXPECT_FALSE(missing_ready);
  EXPECT_EQ(0, missing.calls);

  Observation fault;
  observation = &fault;
  const bool ready = ProbeNativeGpuCopier(path);
  observation = nullptr;
  EXPECT_FALSE(ready);
  ASSERT_EQ(1, fault.calls) << "Native open/validation must reach the injected GBM failure";
  EXPECT_GE(fault.fd, 0);
  ASSERT_GE(fault.status_flags, 0);
  EXPECT_EQ(O_RDWR, fault.status_flags & O_ACCMODE);
  ASSERT_GE(fault.descriptor_flags, 0);
  EXPECT_EQ(FD_CLOEXEC, fault.descriptor_flags & FD_CLOEXEC);
  ASSERT_EQ(0, fault.stat_result);
  EXPECT_TRUE(S_ISCHR(fault.device.st_mode));
  EXPECT_EQ(selected.st_rdev, fault.device.st_rdev);
  EXPECT_EQ(selected.st_dev, fault.device.st_dev);
  EXPECT_EQ(selected.st_ino, fault.device.st_ino);
}
}  // namespace
}  // namespace alloy::guest::media
