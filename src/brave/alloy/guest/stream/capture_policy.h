// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_CAPTURE_POLICY_H_
#define BRAVE_ALLOY_GUEST_STREAM_CAPTURE_POLICY_H_

namespace alloy::guest::stream {
// Chromium may show window.open's OSR widget before CEF associates its browser.
// Both capture backends need that browser's frame-rate settings before starting.
inline bool CanStartOsrCapture(bool has_browser, bool gpu_compositing,
                               bool cpu_reference_consumer) {
  return has_browser && (gpu_compositing || cpu_reference_consumer);
}

// How one OSR widget turns compositor output into paints. Compare whole routes:
// any field can change while the others stay the same.
struct OsrPaintRoute {
  // The requested shared-texture preference.
  bool shared_texture = false;
  // Alloy, not Viz, recovers a failed shared-texture copy.
  bool recovery_managed = false;
  // CPU pictures come from timestamped capture, also without GPU compositing.
  bool cpu_reference = false;
  // The direct software display paints. Applied when the route changes.
  bool direct_display = false;

  bool operator==(const OsrPaintRoute&) const = default;
};

// `guest` is the guest runtime; `bound` means that the widget's browser has a
// registered Alloy GPU binding.
constexpr OsrPaintRoute ResolveOsrPaintRoute(bool shared_texture, bool guest,
                                             bool bound) {
  const bool alloy_owned = guest || bound;
  return {.shared_texture = shared_texture,
          .recovery_managed = shared_texture && alloy_owned,
          .cpu_reference = !shared_texture && alloy_owned,
          .direct_display = !alloy_owned};
}
}  // namespace alloy::guest::stream
#endif
