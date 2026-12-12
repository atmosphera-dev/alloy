// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_time_bridge.h"
namespace alloy::guest::media {
namespace {
thread_local const SourceReference* frame = nullptr;
thread_local const SourceReference* audio = nullptr;
}
ScopedSourceReference::ScopedSourceReference(Kind kind, SourceReference value)
    : kind_(kind), value_(value), previous_(kind == Kind::kFrame ? frame : audio) {
  (kind == Kind::kFrame ? frame : audio) = &value_;
}
ScopedSourceReference::~ScopedSourceReference() {
  (kind_ == Kind::kFrame ? frame : audio) = previous_;
}
const SourceReference* ScopedSourceReference::Frame() { return frame; }
const SourceReference* ScopedSourceReference::Audio() { return audio; }
}  // namespace alloy::guest::media
