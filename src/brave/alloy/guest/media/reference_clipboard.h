// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_CLIPBOARD_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_CLIPBOARD_H_

#include "include/alloy/alloy_guest_integration.h"

#include <memory>

struct wl_data_device_manager;
struct wl_display;
struct wl_seat;

namespace alloy::reference {

class ClipboardRequests;

// Attach before the interactive view navigates. No native service handles cross
// the guest boundary. Only the app's interactive Wayland loop owns the device.
std::shared_ptr<ClipboardRequests> StartReferenceClipboard(
    CefRefPtr<AlloyGuestIntegration> integration);

class WaylandClipboard {
 public:
  WaylandClipboard(wl_display* display, std::shared_ptr<ClipboardRequests> requests);
  ~WaylandClipboard();
  void SetManager(wl_data_device_manager* manager);
  void SetSeat(wl_seat* seat);
  void Focus(bool focused);
  void Key(uint32_t serial, uint64_t document);
  void Pump(uint64_t document, uint64_t now);

 private:
  class State;
  std::unique_ptr<State> state_;
};

}  // namespace alloy::reference
#endif  // BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_CLIPBOARD_H_
