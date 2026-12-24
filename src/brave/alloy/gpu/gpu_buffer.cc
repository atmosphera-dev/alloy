// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/gpu/gpu_buffer.h"

#include <fcntl.h>
#include <mutex>
#include <utility>
#include <vector>

namespace alloy::gpu {
namespace {

class Buffer final : public AlloyGpuBuffer {
 public:
  Buffer(GpuAllocation allocation,
         std::shared_ptr<GpuRetirements> retirements,
         std::function<void()> release,
         std::function<bool(int)> validate_fence,
         std::function<void()> failed)
      : allocation_(std::move(allocation)),
        retirements_(std::move(retirements)),
        release_(std::move(release)),
        validate_fence_(std::move(validate_fence)),
        failed_(std::move(failed)) {}

  uint64_t GetAdapterDevice() override { return allocation_.layout.adapter; }
  uint32_t GetDrmFormat() override { return allocation_.layout.format; }
  uint64_t GetModifier() override { return allocation_.layout.modifier; }
  size_t GetPlaneCount() override { return allocation_.planes.size(); }

  uint32_t GetPlaneStride(size_t plane) override {
    return plane < allocation_.layout.planes.size()
               ? allocation_.layout.planes[plane].stride
               : 0;
  }

  uint64_t GetPlaneOffset(size_t plane) override {
    return plane < allocation_.layout.planes.size()
               ? allocation_.layout.planes[plane].offset
               : 0;
  }

  int CopyPlaneHandle(size_t plane) override {
    if (plane >= GetPlaneCount() || !allocation_.planes[plane].is_valid()) {
      return -1;
    }
    return fcntl(allocation_.planes[plane].get(), F_DUPFD_CLOEXEC, 0);
  }

  int CopyAcquireFence() override {
    if (!allocation_.acquire.is_valid()) {
      return -1;
    }
    return fcntl(allocation_.acquire.get(), F_DUPFD_CLOEXEC, 0);
  }

  bool AddReleaseFence(int fd) override {
    base::ScopedFD copy(fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1);
    if (!copy.is_valid() || !validate_fence_ || !validate_fence_(copy.get())) {
      return false;
    }
    std::lock_guard lock(mutex_);
    fences_.push_back(std::move(copy));
    return true;
  }

 private:
  ~Buffer() override {
    allocation_.planes.push_back(std::move(allocation_.acquire));
    retirements_->Retire(
        std::move(allocation_.planes), std::move(fences_),
        [release = std::move(release_), failed = std::move(failed_)](
            bool success) {
          if (success) {
            if (release) release();
          } else if (failed) {
            failed();
          }
        });
  }

  GpuAllocation allocation_;
  const std::shared_ptr<GpuRetirements> retirements_;
  std::function<void()> release_;
  const std::function<bool(int)> validate_fence_;
  std::function<void()> failed_;
  std::mutex mutex_;
  std::vector<base::ScopedFD> fences_;
  IMPLEMENT_REFCOUNTING(Buffer);
};

}  // namespace

CefRefPtr<AlloyGpuBuffer> MakeValidatedGpuBuffer(
    GpuAllocation allocation,
    std::shared_ptr<GpuRetirements> retirements,
    std::function<void()> release,
    std::function<bool(int)> validate_fence,
    std::function<void()> failed) {
  if (!retirements) {
    if (release) release();
    return nullptr;
  }
  return new Buffer(std::move(allocation), std::move(retirements),
                    std::move(release), std::move(validate_fence),
                    std::move(failed));
}

}  // namespace alloy::gpu
