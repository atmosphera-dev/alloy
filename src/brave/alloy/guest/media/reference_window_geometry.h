// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_WINDOW_GEOMETRY_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_WINDOW_GEOMETRY_H_

#include <optional>

namespace alloy::reference {
// XDG sizes are logical; the negotiated frame and native buffer are pixels.
struct WindowGeometry {
  int width = 960, height = 540;
  double scale = 1;
  bool operator==(const WindowGeometry&) const = default;
  void SuggestSize(int w, int h) {
    if (w > 0) width = w;
    if (h > 0) height = h;
  }
  bool MatchesBuffer(const std::optional<WindowGeometry>& configured, int w, int h) const {
    return configured && *configured == *this && w == width * scale && h == height * scale;
  }
};
}  // namespace alloy::reference
#endif
