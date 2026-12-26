// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef UI_BASE_CLIPBOARD_ALLOY_DESKTOP_CLIPBOARD_H_
#define UI_BASE_CLIPBOARD_ALLOY_DESKTOP_CLIPBOARD_H_

#include "ui/base/clipboard/clipboard_constants.h"
#include "ui/ozone/public/platform_clipboard.h"

namespace ui {

// What the desktop gets of a copy: everything but the address of the page it was
// made on. Any program can read the desktop clipboard, and its managers keep what
// they see, so the address of a visited page would outlive its site record.
// Pasting inside the app needs no desktop for it: ClipboardOzone reads its own copy.
inline PlatformClipboard::DataMap AlloyDesktopClipboardData(PlatformClipboard::DataMap data) {
  data.erase(kMimeTypeSourceUrl);
  return data;
}

}  // namespace ui
#endif  // UI_BASE_CLIPBOARD_ALLOY_DESKTOP_CLIPBOARD_H_
