// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PICTURE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PICTURE_H_
// App-only snapshot, not a library fallback or another transport. Each queue
// owns its own Picture value/reference; immutable readback bytes can be shared.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include "brave/alloy/guest/media/reference_pixels.h"
#include "brave/alloy/guest/media/reference_window_geometry.h"
#include "include/alloy/alloy_guest_stream.h"
namespace alloy::reference {
struct ReadbackTiming {
  bool cached_xe = false, staging_recreated = false, destination_reprovisioned = false;
  uint64_t setup_us = 0, acquire_us = 0, blit_us = 0, register_us = 0;
  uint64_t release_wait_us = 0, begin_cpu_us = 0, copy_us = 0, end_cpu_us = 0;
  uint64_t staging_setup_us = 0, destination_setup_us = 0, destination_us = 0;
  uint64_t total_us = 0;
};

class GpuReader;
// Identity is decoded from the same immutable leased image, whether or not
// the recorder accepts it. Native GPU presentation need not wait for decoding.
class PictureIdentity {
 public:
  void Publish(std::string fields) { std::lock_guard lock(mutex_); fields_ = std::move(fields); }
  std::string Fields() const { std::lock_guard lock(mutex_); return fields_; }
 private:
  mutable std::mutex mutex_;
  std::string fields_;
};
struct Picture {
  struct Metadata {
    uint64_t reference, document, generation;
    bool has_reference;
    int width, height;
  };
  CefRefPtr<AlloyGuestFrame> frame;
  std::shared_ptr<const PixelStorage> pixels;
  // App queue readiness, not a replacement for the source session reference.
  uint64_t ready_app_us = 0;
  uint64_t readback_ready_app_us = 0;
  uint64_t acquire_ready_app_us = 0;
  std::shared_ptr<PictureIdentity> identity;
  std::shared_ptr<std::atomic<uint64_t>> click_marker;
  GpuReader* gpu_reader = nullptr;  // SDK consumer owns it until Player has drained.
  std::optional<ReadbackTiming> readback_timing;
  std::function<void(const Picture&)> on_readback;
  std::shared_ptr<const Metadata> metadata;
  std::optional<WindowGeometry> geometry;
  void ReleaseFrameAfterReadback() {
    metadata = std::make_shared<Metadata>(Metadata{GetReferenceTimeUs(), GetDocumentId(), GetGeneration(),
        HasReferenceTime(), GetWidth(), GetHeight()});
    frame = nullptr; gpu_reader = nullptr; on_readback = {};
  }
  uint64_t GetReferenceTimeUs() const { return metadata ? metadata->reference : frame->GetReferenceTimeUs(); }
  uint64_t GetDocumentId() const { return metadata ? metadata->document : frame->GetDocumentId(); }
  uint64_t GetGeneration() const { return metadata ? metadata->generation : frame->GetGeneration(); }
  bool HasReferenceTime() const { return metadata ? metadata->has_reference : frame->HasReferenceTime(); }
  int GetWidth() const { return metadata ? metadata->width : frame->GetWidth(); }
  int GetHeight() const { return metadata ? metadata->height : frame->GetHeight(); }
  size_t GetStride() const { return pixels ? size_t(GetWidth()) * 4 : frame->GetStride(); }
  size_t GetByteSize() const { return pixels ? pixels->size() : frame->GetByteSize(); }
  size_t ReadPixels(void* out, size_t size, size_t offset) const {
    if (!pixels) return frame->ReadPixels(out, size, offset);
    if (!out || offset >= pixels->size()) return 0;
    size = std::min(size, pixels->size() - offset);
    memcpy(out, pixels->data() + offset, size); return size;
  }
};
// Native imports are serialized by the app reader, never cached for lifetime
// proofs. It checks adapter identity, waits acquire and registers real release.
class GpuReader {
 public:
  struct CompletedReadback {
    std::shared_ptr<const PixelStorage> pixels;
    ReadbackTiming timing;
  };
  class PendingReadback {
   public:
    virtual ~PendingReadback() = default;
    virtual CompletedReadback Complete() = 0;
  };
  explicit GpuReader(const std::string& node);
  ~GpuReader();
  std::shared_ptr<const PixelStorage> Read(CefRefPtr<AlloyGuestFrame> frame);
  // The FIFO recorder reserves slot until Complete returns. A null token or
  // missing pixels fails the recorder; a failed staging allocation is not reused.
  std::shared_ptr<PendingReadback> Submit(CefRefPtr<AlloyGuestFrame> frame, size_t slot);
  void OnSessionClosed();
 private:
  class State;
  std::unique_ptr<State> state_;
};
}  // namespace alloy::reference
#endif
