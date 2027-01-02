// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "cef/include/alloy/alloy_view.h"

#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef/browser/context.h"
#include "cef/libcef/browser/thread_util.h"
#include "cef/libcef/common/api_version_util.h"
#include "content/public/browser/alloy_view_zoom.h"

bool AlloySetZoomPerView(CefRefPtr<CefBrowserHost> host, bool per_view) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!host || !CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT()) {
    return false;
  }
  auto* contents = static_cast<CefBrowserHostBase*>(host.get())->GetWebContents();
  if (!contents) {
    return false;
  }
  content::SetAlloyZoomPerView(*contents, per_view);
  return true;
}
