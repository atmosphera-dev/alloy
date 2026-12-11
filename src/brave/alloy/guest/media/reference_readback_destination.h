// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_READBACK_DESTINATION_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_READBACK_DESTINATION_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include "brave/alloy/guest/media/reference_pixels.h"

namespace alloy::reference {

// The submitter serializes SetGeometry and Take. Leases can be returned from
// any reader thread, even after a resize or after the pool is destroyed.
template <size_t Capacity, typename Storage = PixelStorage>
class ReadbackDestinations {
 private:
  struct Slot {
    Slot(size_t row_bytes, int height)
        : pixels(row_bytes * height), row_bytes(row_bytes), height(height) {}
    Storage pixels;
    const size_t row_bytes;
    const int height;
    std::atomic<bool> busy = false;
  };
  struct ReturnSlot {
    std::shared_ptr<Slot> owner;
    void operator()(Slot* slot) const {
      slot->busy.store(false, std::memory_order_release);
    }
  };

 public:
  class Lease {
   public:
    explicit operator bool() const { return bool(slot_); }
    const Storage& pixels() const { return slot_->pixels; }

    void CopyRows(const void* surface, size_t pitch) {
      const auto* source = static_cast<const uint8_t*>(surface);
      const size_t row_bytes = slot_->row_bytes;
      // Linear ARGB8888 is BGRA on the wire. Strip pitch padding without
      // converting channels or changing the upper-left row order.
      for (int y = 0; y < slot_->height; ++y)
        memcpy(slot_->pixels.data() + y * row_bytes, source + y * pitch, row_bytes);
    }

   private:
    friend class ReadbackDestinations;
    std::unique_ptr<Slot, ReturnSlot> slot_;
  };

  // The staging surface has already validated the packed extent. Only this
  // boundary provisions backing storage; no zero-fill before the row copy.
  bool SetGeometry(int width, int height) {
    if (width == width_ && height == height_) return false;
    for (auto& slot : slots_) {
      // Only leased slots from a previous geometry survive this replacement.
      slot = std::make_shared<Slot>(size_t(width) * 4, height);
    }
    width_ = width;
    height_ = height;
    return true;
  }

  Lease Take() {
    Lease lease;
    for (const auto& slot : slots_) {
      // Synchronizes with the last read of the previous immutable alias.
      if (!slot || slot->busy.load(std::memory_order_acquire)) continue;
      slot->busy.store(true, std::memory_order_relaxed);
      lease.slot_ = {slot.get(), ReturnSlot{slot}};
      break;
    }
    return lease;
  }

 private:
  std::array<std::shared_ptr<Slot>, Capacity> slots_;
  int width_ = 0, height_ = 0;
};

}  // namespace alloy::reference
#endif
