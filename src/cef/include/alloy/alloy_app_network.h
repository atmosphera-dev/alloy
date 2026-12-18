// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_APP_NETWORK_H_
#define ALLOY_INCLUDE_ALLOY_APP_NETWORK_H_
#pragma once

#include "include/cef_browser.h"
#include "include/cef_request.h"
#include "include/cef_request_context.h"
#include "include/cef_response.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)
///
/// EXPERIMENTAL: Receives an app request's response on browser UI.
///
/*--cef(source=client,added=experimental)--*/
class AlloyAppRequestClient : public virtual CefBaseRefCounted {
 public:
  ///
  /// Receive the next response bytes. The buffer is borrowed for this call.
  /// The request may be cancelled or released from within this callback.
  ///
  /*--cef()--*/
  virtual void OnData(const void* data, size_t data_length) = 0;

  ///
  /// Receive the terminal network result. |response| is a read-only copy of
  /// the final response when headers are available, otherwise NULL. HTTP
  /// errors are reported via the HTTP status. Cancellation reports ERR_ABORTED.
  ///
  /*--cef(optional_param=response)--*/
  virtual void OnComplete(cef_errorcode_t error,
                          CefRefPtr<CefResponse> response) = 0;
};

///
/// EXPERIMENTAL: Cancellable handle to a regular-profile app request.
///
/*--cef(source=library,added=experimental)--*/
class AlloyAppRequest : public virtual CefBaseRefCounted {
 public:
  ///
  /// On browser UI, stop receiving data and schedule OnComplete, if the
  /// request has not finished. Releasing the last handle also cancels.
  ///
  /*--cef()--*/
  virtual void Cancel() = 0;
};

///
/// EXPERIMENTAL: Start an HTTP(S) request using an initialized regular
/// |context|, on browser UI. Use ADBLOCK_SUBSCRIPTION or EMBEDDER_ASSET. Alloy
/// copies the URL, method, headers and optional upload of one bytes element.
/// Return NULL for an unavailable context or a request that cannot be queued.
/// For a returned handle, callbacks start after this function returns.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyAppRequest> AlloyCreateAppRequest(
    CefRefPtr<CefRequestContext> context,
    alloy_app_request_purpose_t purpose,
    CefRefPtr<CefRequest> request,
    CefRefPtr<AlloyAppRequestClient> client);

///
/// EXPERIMENTAL: Queue an app-owned HTTP(S) download on browser UI using
/// |browser| and its regular profile. Only APP_DOWNLOAD is accepted. An
/// empty |suggested_name| leaves the name up to the download manager. True
/// means queued; use the browser's CefDownloadHandler to follow the download.
///
/*--cef(added=experimental,optional_param=suggested_name)--*/
bool AlloyStartAppDownload(CefRefPtr<CefBrowserHost> browser,
                           alloy_app_request_purpose_t purpose,
                           const CefString& url,
                           const CefString& suggested_name);
#endif  // CEF_API_ADDED(CEF_EXPERIMENTAL)

#endif  // ALLOY_INCLUDE_ALLOY_APP_NETWORK_H_
