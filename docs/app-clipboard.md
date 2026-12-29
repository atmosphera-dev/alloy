<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Copy and paste through the app

With `--ozone-platform=headless`, which [GPU frames of regular views](regular-gpu-frames.md)
need, the browser has no desktop. Without help a copy stays inside the browser,
and pages can paste only that. Include `include/alloy/alloy_clipboard.h` and
connect the clipboard of your toolkit:

1. After `CefInitialize`, on browser UI, call `AlloySetClipboardHandler(handler)`.
   It serves all regular contexts of the process.
2. `OnCopy` brings what a page copied, by format: `text/plain`, `text/html`
   (both UTF-8), `image/png` and others. Put it on the desktop's clipboard.
3. Call `AlloyClipboardChanged(selection)` when something else was copied on the
   desktop, not for your own `OnCopy`. Until then pages paste the page's copy
   without asking you.
4. `GetFormats` and `OnRead` are asked when a page may paste. Answer a read at once
   or later, on any thread, with `Complete`. Dropping the callback means "nothing".

`selection` is true for the text selected with the mouse, which Linux desktops
paste with the middle button. Ignore it if your app has no such thing.

With the `x11` and `wayland` platforms the browser reaches the clipboard itself, and
`AlloySetClipboardHandler` returns false. Guest sessions have their own provider,
see [guest integration](guest-integration.md#clipboard).

What an app gets never contains the address of the page. A memory or stateless
context does not make a copy private: the text is on the desktop's clipboard then,
as in every browser.
