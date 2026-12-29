// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_CLIPBOARD_H_
#define ALLOY_INCLUDE_ALLOY_CLIPBOARD_H_
#pragma once

#include <vector>

#include "include/cef_values.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)
///
/// EXPERIMENTAL: Copied content by format, for example "text/plain", "text/html"
/// (UTF-8) or "image/png". Without formats a page has cleared the clipboard.
///
/*--cef(source=library,added=experimental)--*/
class AlloyClipboardContent : public virtual CefBaseRefCounted {
 public:
  ///
  /// Copy the names of the formats.
  ///
  /*--cef()--*/
  virtual void GetFormats(std::vector<CefString>& formats) = 0;
  ///
  /// Return the bytes of |format|, or NULL if it is absent or empty.
  ///
  /*--cef()--*/
  virtual CefRefPtr<CefBinaryValue> GetData(const CefString& format) = 0;
};

///
/// EXPERIMENTAL: Answer to one read of the app's clipboard.
///
/*--cef(source=library,added=experimental)--*/
class AlloyClipboardReadCallback : public virtual CefBaseRefCounted {
 public:
  ///
  /// Hand over the bytes, or NULL for nothing. Call on any thread, during the
  /// read or later; only the first call counts. Releasing the callback without a
  /// call answers with nothing.
  ///
  /*--cef(optional_param=data)--*/
  virtual void Complete(CefRefPtr<CefBinaryValue> data) = 0;
};

///
/// EXPERIMENTAL: The desktop's clipboard as the app knows it. Called on browser
/// UI. |selection| is true for the text selected with the mouse, which Linux
/// desktops paste with the middle button, false for copy and paste.
///
/*--cef(source=client,added=experimental)--*/
class AlloyClipboardHandler : public virtual CefBaseRefCounted {
 public:
  ///
  /// A page copied |content|. Put it on the desktop's clipboard.
  ///
  /*--cef()--*/
  virtual void OnCopy(bool selection,
                      CefRefPtr<AlloyClipboardContent> content) = 0;
  ///
  /// Name the formats that the desktop's clipboard has now.
  ///
  /*--cef()--*/
  virtual void GetFormats(bool selection, std::vector<CefString>& formats) = 0;
  ///
  /// A page may paste and needs |format|. Answer with |callback|.
  ///
  /*--cef()--*/
  virtual void OnRead(bool selection,
                      const CefString& format,
                      CefRefPtr<AlloyClipboardReadCallback> callback) = 0;
};

///
/// EXPERIMENTAL: Connect regular views to the desktop's clipboard through the
/// app, for all contexts of the process. Needed only with
/// `--ozone-platform=headless`, where the browser has no desktop: without a
/// handler, copies stay inside it. Call on browser UI after CefInitialize. NULL
/// disconnects. Returns false on other platforms, which reach the clipboard
/// themselves, and in a wrong state or thread. Guest sessions have their own
/// provider.
///
/*--cef(added=experimental,optional_param=handler)--*/
bool AlloySetClipboardHandler(CefRefPtr<AlloyClipboardHandler> handler);

///
/// EXPERIMENTAL: Tell the browser that the desktop's clipboard changed. Leave out
/// changes that come from your own OnCopy: until the next change pages paste what
/// was copied in them without asking you. Browser UI. Returns false without a
/// handler.
///
/*--cef(added=experimental)--*/
bool AlloyClipboardChanged(bool selection);
#endif  // CEF_API_ADDED(CEF_EXPERIMENTAL)
#endif  // ALLOY_INCLUDE_ALLOY_CLIPBOARD_H_
