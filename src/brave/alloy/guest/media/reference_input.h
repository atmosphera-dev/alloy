// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_INPUT_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_INPUT_H_

#include <sys/mman.h>

#include "brave/alloy/guest/media/reference_wayland.h"
#include "include/alloy/alloy_input.h"

namespace alloy::reference {
// Only protocol adaptation: no layout, scroll, button, or repeat policy here.
inline CefRefPtr<AlloyRawInput> MakeRawInput(const WindowInput& e) {
  switch (e.kind) {
    case WindowInput::kKeymap: {
      if (!e.code) return nullptr;
      auto* bytes = mmap(nullptr, e.code, PROT_READ, MAP_PRIVATE, e.fd, 0);
      if (bytes == MAP_FAILED) return nullptr;
      auto raw = AlloyInputKeymap(bytes, e.code);
      munmap(bytes, e.code);
      return raw;
    }
    case WindowInput::kModifiers:
      return AlloyInputModifiers(e.code, e.latched, e.locked, e.group);
    case WindowInput::kKey:
      return AlloyInputKey("wayland", e.captured, e.code, e.state);
    case WindowInput::kEnter: case WindowInput::kMove: case WindowInput::kLeave:
      return AlloyInputMotion("wayland", e.captured, e.kind == WindowInput::kEnter ? 0 :
          e.kind == WindowInput::kMove ? 1 : 2, e.x, e.y);
    case WindowInput::kButton:
      return AlloyInputButton("wayland", e.captured, e.code, e.state, e.x, e.y);
    case WindowInput::kWheel:
      return AlloyInputAxis("wayland", e.captured, e.axis_source, e.x, e.y,
          e.horizontal.dip, e.horizontal.has120, e.horizontal.value120, e.horizontal.stop,
          e.vertical.dip, e.vertical.has120, e.vertical.value120, e.vertical.stop);
    case WindowInput::kFocus: case WindowInput::kCaptureLost:
      return AlloyInputFocus("wayland", e.captured, e.state, e.kind == WindowInput::kCaptureLost);
    case WindowInput::kRepeatInfo:
      return AlloyInputRepeat(e.repeat_rate, e.repeat_delay);
    case WindowInput::kRepeatTick:
      return AlloyInputRepeatTick(e.captured);
  }
  return nullptr;
}
}  // namespace alloy::reference
#endif
