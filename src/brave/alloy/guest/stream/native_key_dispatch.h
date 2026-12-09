// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_NATIVE_KEY_DISPATCH_H_
#define BRAVE_ALLOY_GUEST_STREAM_NATIVE_KEY_DISPATCH_H_

#include "brave/alloy/guest/stream/input.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/weak_document_ptr.h"

namespace alloy::guest::stream {

// A cleanup can outlive the app target, not the document to which the down
// went. In particular, a cached RFH need not still be the primary document.
inline Input::SendKey BindNativeKey(CefRefPtr<CefBrowser> browser) {
  auto host = CefBrowserHostBase::FromBrowser(browser);
  auto* contents = host->GetWebContents();
  auto* frame = contents ? contents->GetPrimaryMainFrame() : nullptr;
  if (!frame) return {};
  return [host, document = frame->GetWeakDocumentPtr()](const CefKeyEvent& event) {
    auto* current = host->GetWebContents();
    auto* original = document.AsRenderFrameHostIfValid();
    if (original && current && current->GetPrimaryMainFrame() == original)
      host->SendKeyEvent(event);
  };
}

}  // namespace alloy::guest::stream
#endif
