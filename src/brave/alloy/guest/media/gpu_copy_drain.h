// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_GPU_COPY_DRAIN_H_
#define BRAVE_ALLOY_GUEST_MEDIA_GPU_COPY_DRAIN_H_
namespace alloy::guest::media {
class GpuCopyDrain {
 public:
  template <typename Finish>
  void Drain(const Finish& finish) {
    if (drained_) return;
    finish();
    drained_ = true;
  }
 private:
  bool drained_ = false;
};
}  // namespace alloy::guest::media
#endif
