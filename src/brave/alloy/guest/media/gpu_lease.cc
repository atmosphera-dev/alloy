// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/gpu_lease.h"

#include <utility>

#include "brave/alloy/gpu/gpu_buffer.h"

namespace alloy::guest::media {
namespace {

class Frame final : public AlloyGuestFrame {
 public:
  Frame(stream::FrameInfo info,
        CefRefPtr<AlloyGpuBuffer> buffer,
        std::shared_ptr<stream::FrameMembership> membership)
      : info_(std::move(info)),
        buffer_(std::move(buffer)),
        membership_(std::move(membership), this) {}

  CefRefPtr<AlloyGpuBuffer> GetGpuBuffer() override { return buffer_; }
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
  bool HasAdvertsHidden() override { return info_.adverts_hidden; }
  int GetWidth() override { return info_.width; }
  int GetHeight() override { return info_.height; }
  size_t GetStride() override { return 0; }
  size_t GetByteSize() override { return info_.bytes; }
  size_t ReadPixels(void*, size_t, size_t) override { return 0; }

 private:
  ~Frame() override = default;
  const stream::FrameInfo info_;
  const CefRefPtr<AlloyGpuBuffer> buffer_;
  const stream::FrameMembership::Registration membership_;
  IMPLEMENT_REFCOUNTING(Frame);
};

}  // namespace

CefRefPtr<AlloyGuestFrame> MakeValidatedGpuFrame(
    stream::FrameInfo info,
    GpuAllocation allocation,
    std::shared_ptr<GpuRetirements> retirements,
    std::function<void()> release,
    std::function<bool(int)> validate_fence,
    std::function<void()> failed,
    std::shared_ptr<stream::FrameMembership> membership) {
  auto buffer = alloy::gpu::MakeValidatedGpuBuffer(
      std::move(allocation), std::move(retirements), std::move(release),
      std::move(validate_fence), std::move(failed));
  if (!buffer) return nullptr;
  return new Frame(std::move(info), std::move(buffer), std::move(membership));
}

CefRefPtr<AlloyGuestFrame> ImportGpuFrame(
    stream::FrameInfo info,
    std::vector<base::ScopedFD> handles,
    std::shared_ptr<GpuRetirements> retirements,
    std::function<void()> release,
    std::function<void()> failed,
    std::shared_ptr<stream::FrameMembership> membership) {
  uint64_t bytes = 0;
  if (!retirements || !GpuLayoutBytes(info.gpu, info.width, info.height, &bytes) ||
      bytes != info.bytes || info.stride ||
      handles.size() != info.gpu.planes.size() + 1) {
    release();
    return nullptr;
  }
  GpuAllocation allocation;
  allocation.layout = info.gpu;
  allocation.acquire = std::move(handles.back());
  handles.pop_back();
  allocation.planes = std::move(handles);
  if (!ValidateGpuHandles(allocation)) {
    release();
    return nullptr;
  }
  return MakeValidatedGpuFrame(std::move(info), std::move(allocation),
                               std::move(retirements), std::move(release),
                               IsSyncFile, std::move(failed),
                               std::move(membership));
}

}  // namespace alloy::guest::media
