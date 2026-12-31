// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/frame_pool.h"

#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "brave/alloy/guest/session/extensions.h"

namespace alloy::guest::stream {
bool PackFrame(const FrameInfo& info, std::string* payload) {
  std::string format = "BGRA8-premultiplied-sRGB-full";
  if (!info.gpu.planes.empty() && !media::PackGpuLayout(info.gpu, &format)) return false;
  return PackFields({std::to_string(info.token), std::to_string(info.generation),
      std::to_string(info.sequence), std::to_string(info.dropped),
      std::to_string(info.time_us), std::to_string(info.surface),
      std::to_string(info.width), std::to_string(info.height),
      std::to_string(info.stride), std::to_string(info.bytes),
      format, info.has_reference ? "1" : "0",
      std::to_string(info.reference_time_us), std::to_string(info.source_time_us),
      info.adverts_hidden ? "1" : "0"}, payload);
}
bool UnpackFrame(const Owner& owner, const std::string& payload, FrameInfo* info) {
  std::vector<std::string> fields;
  uint64_t values[10] = {};
  uint64_t reference = 0;
  int64_t source = 0;
  if (!UnpackFields(payload, 15, &fields) ||
      (fields[11] != "0" && fields[11] != "1") ||
      (fields[14] != "0" && fields[14] != "1") ||
      !ParseUnsigned(fields[12], &reference) || !ParseSigned(fields[13], &source) ||
      (fields[11] == "0" && reference != 0)) return false;
  for (size_t i = 0; i < 10; ++i)
    if (!ParseUnsigned(fields[i], &values[i])) return false;
  if (!values[0] || !values[1] || !values[2] || values[5] > 1 ||
      values[6] > std::numeric_limits<int>::max() ||
      values[7] > std::numeric_limits<int>::max()) return false;
  size_t stride = 0, bytes = 0;
  media::GpuLayout gpu;
  if (fields[10] == "BGRA8-premultiplied-sRGB-full") {
    if (!FrameBytes(values[6], values[7], &stride, &bytes) ||
        stride != values[8] || bytes != values[9]) return false;
  } else {
    uint64_t gpu_bytes = 0;
    if (!media::UnpackGpuLayout(fields[10], &gpu) || values[8] != 0 ||
        !media::GpuLayoutBytes(gpu, values[6], values[7], &gpu_bytes) ||
        gpu_bytes != values[9]) return false;
    bytes = gpu_bytes;
  }
  *info = {owner, values[0], values[1], values[2], values[3], values[4], values[5],
           static_cast<int>(values[6]), static_cast<int>(values[7]), stride, bytes,
           fields[11] == "1", reference, source, std::move(gpu), fields[14] == "1"};
  return true;
}

struct FramePool::Slot {
  ~Slot() { if (mapping != MAP_FAILED) munmap(mapping, bytes); }
  base::ScopedFD handle;
  void* mapping = MAP_FAILED;
  size_t bytes = 0;
  FrameInfo info;
  bool leased = false;
};
FramePool::FramePool() = default;
FramePool::~FramePool() = default;
bool FramePool::Configure(uint32_t slots, uint64_t byte_budget) {
  if (retired_ || capacity_ || !slots || !byte_budget ||
      byte_budget > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
      slots > byte_budget / 4) return false;
  capacity_ = slots;
  budget_ = byte_budget;
  return true;
}
std::optional<FrameInfo> FramePool::Capture(
    Owner owner, uint64_t generation, uint64_t surface, int width, int height,
    const void* pixels, uint64_t time_us, std::optional<uint64_t> reference,
    int64_t source_time_us, size_t gpu_slots, uint64_t gpu_bytes) {
  if (retired_ || !capturing_ || !capacity_ || surface > 1 || !generation || !pixels ||
      progress_.sequence[surface] == std::numeric_limits<uint64_t>::max() ||
      progress_.next_token == std::numeric_limits<uint64_t>::max()) return std::nullopt;
  ++progress_.sequence[surface];
  size_t stride = 0, bytes = 0;
  if (!FrameBytes(width, height, &stride, &bytes) || gpu_bytes > budget_ || bytes > budget_ - gpu_bytes) {
    ++progress_.dropped[surface];
    return std::nullopt;
  }
  Slot* selected = nullptr;
  uint64_t allocated = gpu_bytes;
  for (const auto& slot : slots_) {
    allocated += slot->bytes;
    if (!slot->leased && slot->bytes == bytes) selected = slot.get();
  }
  if (!selected) {
    // Free unused extents, never a live lease, before admitting another size.
    std::erase_if(slots_, [&allocated](const auto& slot) {
      if (slot->leased) return false;
      allocated -= slot->bytes;
      return true;
    });
    if (gpu_slots >= capacity_ || slots_.size() >= capacity_ - gpu_slots || bytes > budget_ - allocated) {
      ++progress_.dropped[surface];
      return std::nullopt;
    }
    auto slot = std::make_unique<Slot>();
    slot->handle.reset(memfd_create("alloy-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (!slot->handle.is_valid() || ftruncate(slot->handle.get(), bytes)) {
      ++progress_.dropped[surface];
      return std::nullopt;
    }
    slot->bytes = bytes;
    slot->mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                          slot->handle.get(), 0);
    // Existing producer mapping stays writable; receivers cannot create a
    // writable mapping or modify/resize the memfd, even with a duplicated FD.
    if (slot->mapping == MAP_FAILED ||
        fcntl(slot->handle.get(), F_ADD_SEALS,
               F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL)) {
      ++progress_.dropped[surface];
      return std::nullopt;
    }
    selected = slot.get();
    slots_.push_back(std::move(slot));
  }
  memcpy(selected->mapping, pixels, bytes);
  selected->info = {owner, progress_.next_token++, generation, progress_.sequence[surface],
                    progress_.dropped[surface], time_us, surface, width, height,
                    stride, bytes, reference.has_value(), reference.value_or(0), source_time_us, {}};
  selected->leased = true;
  return selected->info;
}
int FramePool::Handle(uint64_t token) const {
  for (const auto& slot : slots_)
    if (slot->leased && slot->info.token == token) return slot->handle.get();
  return -1;
}
bool FramePool::Release(const Owner& owner, uint64_t token) {
  for (auto slot = slots_.begin(); slot != slots_.end(); ++slot) {
    if ((*slot)->leased && (*slot)->info.owner == owner && (*slot)->info.token == token) {
      if (capturing_) (*slot)->leased = false;
      else slots_.erase(slot);
      return true;
    }
  }
  return false;
}
FrameProgress FramePool::StopCapture() {
  capturing_ = false;
  std::erase_if(slots_, [](const auto& slot) { return !slot->leased; });
  return progress_;
}
uint64_t FramePool::held_bytes() const {
  uint64_t bytes = 0;
  for (const auto& slot : slots_) bytes += slot->bytes;
  return bytes;
}
void FramePool::Drop(const Owner& owner, uint64_t token) {
  for (const auto& slot : slots_) {
    if (slot->leased && slot->info.owner == owner && slot->info.token == token) {
      ++progress_.dropped[slot->info.surface];
      slot->leased = false;
      return;
    }
  }
}
void FramePool::Retire() { retired_ = true; }
}  // namespace alloy::guest::stream
