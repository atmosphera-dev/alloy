// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_TIME_BRIDGE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_TIME_BRIDGE_H_
#include <cstdint>
#include "base/time/time.h"
namespace alloy::guest::media {
struct SourceReference {
  base::TimeTicks reference;
  int64_t source_us = 0;
  uint64_t gap_us = 0;
  base::TimeTicks captured;  // When Chromium took the picture.
};
// Synchronous callback scope, never a retained pointer into CEF's frame/PCM pool.
// Existing CEF ABI/timestamps are unchanged. Alloy reads the original TimeTicks
// before CEF's CPU paint callback discards it or audio truncates it to milliseconds.
class ScopedSourceReference {
 public:
  enum class Kind { kFrame, kAudio };
  ScopedSourceReference(Kind kind, SourceReference value);
  ~ScopedSourceReference();
  ScopedSourceReference(const ScopedSourceReference&) = delete;
  ScopedSourceReference& operator=(const ScopedSourceReference&) = delete;
  static const SourceReference* Frame();
  static const SourceReference* Audio();
 private:
  const Kind kind_;
  const SourceReference value_;
  const SourceReference* previous_;
};
}  // namespace alloy::guest::media
#endif
