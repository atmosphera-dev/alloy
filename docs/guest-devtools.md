<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental guest DevTools

`view->GetDevTools()` returns a private Chrome DevTools Protocol (CDP) channel
to one guest view's page (`include/alloy/alloy_guest_devtools.h`). Messages
travel over the guest session's existing inherited channel. There is no port,
socket, pipe name or DevTools frontend: the app sends CDP commands and builds
its own UI.

Check `IsAvailable("devtools")` in PREPARED, or query
`ALLOY_CAPABILITY_GUEST_DEVTOOLS` through the [status API](status-api.md).

## Start, send, stop

1. In or after the view's `OnReady`, call `GetDevTools()` and `Start(handler)`.
   False means nothing started and no callback follows. After true the handler
   gets exactly one `OnClosed`.
2. Call `SendMessage(message, message_size)` with one UTF-8 JSON command: a
   signed 32-bit integer `id`, a `method` and an optional `params` object. Any
   other key is refused, except an empty or null `sessionId`. The bytes are copied.
   True means queued. Empty, non-UTF-8 or larger than 64 MiB input returns false.
3. `OnMessage` delivers replies, events and refusals in order. The pointer is
   valid only during the callback.
4. Call `Stop()` to detach. Undelivered messages are dropped.

Commands sent to a view that has not loaded a page yet wait for its first page.
Attach and enable domains before `Navigate` to observe the first request.

## Threading and lifetime

Methods are thread-safe and never wait for the guest. Callbacks run on one
dedicated serialized sequence per endpoint, separate from the session's, and
may call the endpoint again. While a callback runs, later messages wait in the
app's memory, so return promptly when a busy page has many events.

| # | Event | Result |
|---:|---|---|
| 1 | Navigation, including to another site | The channel and its enabled domains stay |
| 2 | Renderer crash | The channel stays and reports `Inspector.targetCrashed`; a new navigation resumes. Without a channel, `OnRendererGone` tells the app |
| 3 | `Stop()`, view close or session close | `OnClosed` |
| 4 | Lost guest connection, channel failure, a message over 64 MiB, or DevTools not offered | `OnUnavailable`, then `OnClosed` |

`OnClosed` is always the last callback and precedes the session's `OnClosed`.
Pending commands get no reply after it. `GetDevTools()` then returns a new
endpoint, also from inside `OnClosed`; the new endpoint's callbacks begin after
that callback returns. A closed view returns null.

## Allowed and refused commands

The guest checks every command against a fixed list of methods before Chromium
sees it: `kAllowedMethods` in
[`cdp_gate.cc`](../src/brave/alloy/guest/devtools/cdp_gate.cc). Anything not
listed is refused, also in an allowed domain. A refusal is a normal error reply
with the command's `id`, code `-32601` and a reason. An allowed command can still
fail with Chromium's own error.

Chromium never receives the app's text. The guest builds a new command from the
`id`, `method` and `params` it checked, so a repeated key or an escaped key name
can't mean one thing to the check and another to Chromium. The last of repeated
keys counts.

Allowed domains: `Runtime`, `Log`, `DOM`, `CSS`, `Page`, `Network`, `Fetch`,
`IO` (`read` and `close`), `Performance` and `Emulation`, with these exceptions:

| # | Refused | Reason |
|---:|---|---|
| 1 | `Input.*` | All input goes through [`AlloyInputSeat`](shared-input.md) or the guest stream |
| 2 | `Target.*`, `Browser.*`, any `sessionId` | The channel belongs to one view; the app owns views and sessions |
| 3 | `Tracing.*`, `Profiler.*`, `HeapProfiler.*` | No recording facilities in a guest |
| 4 | `DOM.setFileInputFiles`, `DOM.getFileInfo`, `Page.setDownloadBehavior`, `Storage.*` | No host paths; use [native integration](guest-integration.md) for files and downloads |
| 5 | `Page.printToPDF`, `Page.startScreencast` | Use the guest stream or `Page.captureScreenshot`, which returns its image in the reply |
| 6 | `Network.loadNetworkResource` | It would fetch outside any page |
| 7 | `Page.close` | Use `AlloyGuestView::Close` |
| 8 | `Runtime.terminateExecution`, `Runtime.getIsolateId`, `Runtime.getHeapUsage` | Chromium allows them to trusted clients only, and a guest channel is not one. To bound a script use the `timeout` of `Runtime.evaluate`; for memory use `Performance.getMetrics` |
| 9 | Other domains and unlisted methods | Not reviewed for guests |

The guest attaches as an untrusted Chromium DevTools client without local file
access. This is a second barrier behind the allowlist. Navigating to `file:`
URLs is therefore refused by Chromium too.

`Emulation.setTimezoneOverride` and `Emulation.setLocaleOverride` show a page the
time zone, dates and numbers of another country. The choice stays with the view, also
on other sites, until it is taken back or the channel stops. Chromium keeps it for a
whole renderer, so another open view of the same site can see it too, and a second view
that sets it there can get an error. Use a session of its own for a page that must not
notice. What a site is told about languages in `Accept-Language` does not change with it.

`Page.handleJavaScriptDialog` answers a dialog that is open. Dialogs stay open only
if the app keeps the request it gets from the [native
integration](guest-integration.md#page-dialogs); otherwise they close at once.

Cross-site iframes run as separate CDP targets. The channel reaches the page's
main target only; there is no way to attach to child targets.

## Network data

Network events and bodies are delivered live to the attached app. Alloy writes
none of it to disk and keeps nothing after detach: detaching ends Chromium's
DevTools session, which frees every buffer its domains held, including bodies
kept with `enableDurableMessages`. A body from before a detach cannot be read
after attaching again. The app owns what it received.

`Page.navigate`, page scripts and `Fetch` rewrites remain subject to the
[Network Guard](guard-api.md), Shields and the parental policy. CDP cannot admit
a denied request.

The same rule applies to regular views, which use CEF's
`CefBrowserHost::SendDevToolsMessage` or `ExecuteDevToolsMethod` with a
`CefDevToolsMessageObserver`: live delivery to the app, no Alloy recording. CEF
keeps its DevTools session until the browser closes, even after the last
observer is removed. Send `Network.disable` when finished to free its buffers.
See [inspecting regular views](building-a-browser.md#inspecting-regular-views).

## Verification

Unit coverage is in `alloy_guest_devtools_core_unittests` and
`alloy_guest_devtools_unittests`. `tools/guest_devtools_probe.py` drives a
protected guest through the public SDK and reports `GUEST_DEVTOOLS_PASS`. The
[standalone example](../tools/guest_test_support/sdk_examples/guest_devtools.cc)
builds against an unpacked SDK only.
