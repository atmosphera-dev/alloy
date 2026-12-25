// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_EVENT_SCOPE_H_
#define BRAVE_ALLOY_GUEST_SESSION_EVENT_SCOPE_H_

#include <string_view>

#include "brave/alloy/guest/capture/guest_capture_control.h"
#include "brave/alloy/guest/providers.h"

namespace alloy::guest {
// Whether the app side delivers one extension event to the view's sink. An
// event normally belongs to the document that sent it, so navigation retires
// it. Two kinds belong to the view instead and may arrive under an owner that
// navigation already replaced: every DevTools event, and a capture end, which
// only removes its exact inner capture owner. A closed view gets nothing.
inline bool DeliversExtensionEvent(Feature feature, std::string_view operation,
                                   bool view_open, bool owner_current) {
  return view_open &&
         (owner_current || feature == Feature::kDevTools ||
          (feature == Feature::kCapture && capture::IsCaptureEndEvent(operation)));
}
}  // namespace alloy::guest
#endif  // BRAVE_ALLOY_GUEST_SESSION_EVENT_SCOPE_H_
