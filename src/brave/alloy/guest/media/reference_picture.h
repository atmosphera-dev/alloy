// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PICTURE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PICTURE_H_
// App-only snapshot, not a library fallback or another transport. Each queue
// owns its own Picture value/reference; immutable readback bytes can be shared.
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "include/alloy/alloy_guest_stream.h"
namespace alloy::reference {
struct Picture {
  CefRefPtr<AlloyGuestFrame> frame;
  std::shared_ptr<const std::vector<uint8_t>> pixels;
  // App queue readiness, not a replacement for the source session reference.
  uint64_t ready_app_us = 0;
  uint64_t GetReferenceTimeUs() const { return frame->GetReferenceTimeUs(); }
  uint64_t GetDocumentId() const { return frame->GetDocumentId(); }
  uint64_t GetGeneration() const { return frame->GetGeneration(); }
  bool HasReferenceTime() const { return frame->HasReferenceTime(); }
  int GetWidth() const { return frame->GetWidth(); }
  int GetHeight() const { return frame->GetHeight(); }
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
  explicit GpuReader(const std::string& node);
  ~GpuReader();
  std::shared_ptr<const std::vector<uint8_t>> Read(CefRefPtr<AlloyGuestFrame> frame);
 private:
  class State;
  std::unique_ptr<State> state_;
};
}  // namespace alloy::reference
#endif
