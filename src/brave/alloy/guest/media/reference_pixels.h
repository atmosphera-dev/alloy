// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PIXELS_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PIXELS_H_

#include <cstddef>
#include <cstdint>
#include <memory>

namespace alloy::reference {

// Producers overwrite every byte before sharing a const snapshot.
class PixelStorage {
 public:
  explicit PixelStorage(size_t size)
      : bytes_(std::make_unique_for_overwrite<uint8_t[]>(size)), size_(size) {}
  const uint8_t* data() const { return bytes_.get(); }
  uint8_t* data() { return bytes_.get(); }
  size_t size() const { return size_; }

 private:
  std::unique_ptr<uint8_t[]> bytes_;
  size_t size_;
};

}  // namespace alloy::reference
#endif
