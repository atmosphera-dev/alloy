<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental app networking

Include `include/alloy/alloy_app_network.h` in C++, or
`include/capi/alloy/alloy_app_network_capi.h` in C. Use the headers and
library from the same [experimental SDK](experimental-api.md). Both
entry points run on browser UI and require an initialized regular profile.

| # | `ALLOY_APP_REQUEST_PURPOSE_` suffix | Reviewed use |
|---|---|---|
| 1 | `ADBLOCK_SUBSCRIPTION` | Fetch a filter subscription selected by the embedder |
| 2 | `EMBEDDER_ASSET` | Fetch an application resource |
| 3 | `APP_DOWNLOAD` | Start an embedder-owned download in the native download manager |

## Requests

Replace browser-process `CefURLRequest::Create` calls for these app purposes
with `AlloyCreateAppRequest(context, purpose, request, client)`. Pass an
explicit context and one of the first two purposes. Alloy takes a snapshot
of the HTTP(S) URL, method, headers and optional single bytes upload. Use
`UR_FLAG_NONE`, put the intended media type in `Content-Type`, and omit the
referrer. Alloy rejects duplicate header names, network-managed headers such
as `Cookie`, file or multipart post data, and URL credentials. Requests use no
ambient credentials or HTTP cache and do not prompt for authentication.

Keep the returned handle while the operation is live. NULL means Alloy
could not start and there will be no callback. `OnData` streams borrowed
bytes on browser UI. `OnComplete` runs there once with a network error and,
when headers are available, a read-only `CefResponse`. A non-2xx HTTP status
is in the response; check it separately from the network result. A GET or
HEAD can retry a DNS failure or network change before it has delivered bytes.

`Cancel()` on UI and dropping the last handle both stop delivery. Cancellation
and profile teardown schedule `OnComplete(ERR_ABORTED, NULL)` when the
operation is still pending. Keep UI pumping to receive completion, and release
request handles before `CefShutdown`.

## Downloads

Replace `CefBrowserHost::StartDownload` calls for app-owned downloads with
`AlloyStartAppDownload` with `ALLOY_APP_REQUEST_PURPOSE_APP_DOWNLOAD`.
An empty name leaves naming to the download manager. True means queued;
use the browser's `CefDownloadHandler` for the native save, progress and
cancellation flow. Download ownership stays with the app across resume and
parallel ranges. Page-owned downloads and guest download sinks keep their
existing entry points.

## Guard policy

All three reviewed purposes are classified as `BROWSER_SERVICE`. The owning
profile's [Guard policy](guard-api.md) still applies, including deny-only
parental rules on the class or destination. Redirects, retries and download
continuations also go through the Guard. Observe denials on the owning
`CefRequestContext` with `AlloySetBlockEventObserver`. Events are transient
and have no product history or log.
