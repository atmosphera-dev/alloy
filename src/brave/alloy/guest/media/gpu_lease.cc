// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/gpu_lease.h"
#include <fcntl.h>
#include <mutex>
#include <utility>
namespace alloy::guest::media {
namespace {
class Buffer final : public AlloyGuestGpuBuffer {
 public:
  Buffer(GpuAllocation allocation, std::shared_ptr<GpuRetirements> retirements,
         std::function<void()> release, std::function<bool(int)> validate_fence,
         std::function<void()> failed)
      : allocation_(std::move(allocation)), retirements_(std::move(retirements)),
        release_(std::move(release)), validate_fence_(std::move(validate_fence)),
        failed_(std::move(failed)) {}
  uint64_t GetAdapterDevice() override { return allocation_.layout.adapter; }
  uint32_t GetDrmFormat() override { return allocation_.layout.format; }
  uint64_t GetModifier() override { return allocation_.layout.modifier; }
  size_t GetPlaneCount() override { return allocation_.planes.size(); }
  uint32_t GetPlaneStride(size_t plane) override { return plane < GetPlaneCount() ? allocation_.layout.planes[plane].stride : 0; }
  uint64_t GetPlaneOffset(size_t plane) override { return plane < GetPlaneCount() ? allocation_.layout.planes[plane].offset : 0; }
  int CopyPlaneHandle(size_t plane) override {
    return plane < GetPlaneCount() ? fcntl(allocation_.planes[plane].get(), F_DUPFD_CLOEXEC, 0) : -1;
  }
  int CopyAcquireFence() override { return fcntl(allocation_.acquire.get(), F_DUPFD_CLOEXEC, 0); }
  bool AddReleaseFence(int fd) override {
    base::ScopedFD copy(fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1);
    if (!copy.is_valid() || !validate_fence_(copy.get())) return false;
    std::lock_guard lock(mutex_); fences_.push_back(std::move(copy)); return true;
  }
 private:
  ~Buffer() override {
    allocation_.planes.push_back(std::move(allocation_.acquire));
    retirements_->Retire(std::move(allocation_.planes), std::move(fences_),
        [release = std::move(release_), failed = std::move(failed_)](bool success) {
          if (success) release();
          else if (failed) failed();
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
class Frame final : public AlloyGuestFrame {
 public:
  Frame(stream::FrameInfo info, CefRefPtr<AlloyGuestGpuBuffer> buffer,
        std::shared_ptr<stream::FrameMembership> membership)
      : info_(std::move(info)), buffer_(std::move(buffer)), membership_(std::move(membership), this) {}
  CefRefPtr<AlloyGuestGpuBuffer> GetGpuBuffer() override { return buffer_; }
  uint64_t GetViewId() override { return info_.owner.view; }
  uint64_t GetDocumentId() override { return info_.owner.document; }
  uint64_t GetGeneration() override { return info_.generation; }
  uint64_t GetSurface() override { return info_.surface; }
  uint64_t GetSequence() override { return info_.sequence; }
  uint64_t GetDroppedCount() override { return info_.dropped; }
  uint64_t GetCaptureTimeUs() override { return info_.time_us; }
  bool HasReferenceTime() override { return info_.has_reference; }
  uint64_t GetReferenceTimeUs() override { return info_.reference_time_us; }
  int64_t GetSourceTimeUs() override { return info_.source_time_us; }
  int GetWidth() override { return info_.width; }
  int GetHeight() override { return info_.height; }
  size_t GetStride() override { return 0; }
  size_t GetByteSize() override { return info_.bytes; }
  size_t ReadPixels(void*, size_t, size_t) override { return 0; }
 private:
  ~Frame() override = default;
  const stream::FrameInfo info_;
  const CefRefPtr<AlloyGuestGpuBuffer> buffer_;
  const stream::FrameMembership::Registration membership_;
  IMPLEMENT_REFCOUNTING(Frame);
};
}
CefRefPtr<AlloyGuestFrame> MakeValidatedGpuFrame(stream::FrameInfo info,
    GpuAllocation allocation, std::shared_ptr<GpuRetirements> retirements,
    std::function<void()> release, std::function<bool(int)> validate_fence,
    std::function<void()> failed, std::shared_ptr<stream::FrameMembership> membership) {
  return new Frame(std::move(info), new Buffer(std::move(allocation), std::move(retirements),
      std::move(release), std::move(validate_fence), std::move(failed)), std::move(membership));
}
CefRefPtr<AlloyGuestFrame> ImportGpuFrame(stream::FrameInfo info,
    std::vector<base::ScopedFD> handles, std::shared_ptr<GpuRetirements> retirements,
    std::function<void()> release, std::function<void()> failed,
    std::shared_ptr<stream::FrameMembership> membership) {
  uint64_t bytes = 0;
  if (!retirements || !GpuLayoutBytes(info.gpu, info.width, info.height, &bytes) ||
      bytes != info.bytes || info.stride || handles.size() != info.gpu.planes.size() + 1) {
    release(); return nullptr;
  }
  GpuAllocation allocation;
  allocation.layout = info.gpu;
  allocation.acquire = std::move(handles.back()); handles.pop_back();
  allocation.planes = std::move(handles);
  if (!ValidateGpuHandles(allocation)) { release(); return nullptr; }
  return MakeValidatedGpuFrame(std::move(info), std::move(allocation), std::move(retirements),
      std::move(release), IsSyncFile, std::move(failed), std::move(membership));
}
}  // namespace alloy::guest::media
