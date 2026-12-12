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
}  // namespace alloy::guest::stream
#endif
