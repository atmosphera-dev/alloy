<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental guest mode

`AlloyGuestSession` runs a separate browser process group with one memory or
stateless context. Its views share that context; separate sessions have
separate state and crash groups. The app owns presentation, playback,
permissions and native services. Starting a guest neither initializes CEF
in the app nor changes the app's environment or protection.

[In-process storage modes](profile-modes.md) solve a different problem. The
factories in `alloy_request_context.h` return `CefRequestContext` objects with
the selected storage behavior in the app's CEF instance. `AlloyProfile` opens,
unlocks and locks encrypted backing for those contexts. Neither puts the
browser-host in a guest process or confines its other writers. A guest accepts
no persistent profile root or encryption key. An app can keep an encrypted
in-process context while running separate guests.

## Start, accept and close

1. Use the matching [experimental SDK](experimental-api.md). Bundle
   `alloy_guest_host`, `alloy_guest_engine`, `libcef` and its CEF resources
   together. The library looks for its sibling bootstrap and uses a private
   inherited channel. `AlloyRunGuestHost` is the bundled engine entry.
2. Create immutable settings with `AlloyCreateGuestSettings`: `memory` or
   `stateless`, `keep` or stateless-only `cut`, minimum filesystem protection,
   and optional read-only list data. `AlloyStartGuestSession` returns null for
   invalid inputs or an unavailable platform; asynchronous failures arrive
   through the handler.
3. In `OnPrepared(session, protection, capabilities)`, inspect the achieved
   protection and query needed capabilities separately. Call `Accept()` or
   decline with `Close()`. A true return from `Accept()` means queued; wait
   for `OnStateChanged(..., "ACTIVE")`. Required protection that is missing
   refuses admission without a weaker retry. No requested URL loads before
   acceptance.
4. Call `CreateView(width, height, handler)` in ACTIVE. `OnReady` delivers a
   headless `AlloyGuestView` with native navigation admission and typed
   endpoints. It is not a remote `CefBrowser`. `Navigate()` returns a local
   request ID or zero if rejected; each admitted request gets one completion,
   including cancellation or renderer loss. The next app request can recover
   in a new renderer. `GoBack()`, `GoForward()`, `Reload(ignore_cache)` and
   `Stop()` control the same view, and `OnNavigationStateChanged` reports its
   URL, history and loading state. See
   [navigation controls](guest-sessions.md#navigation-controls).
   Browser-host death ends the session.
5. Call `Close()` explicitly; dropping a reference is not a shutdown request.
   Close stops admission and retires views and their endpoints. Page unload
   handlers can delay graceful teardown. If the app chooses to escalate,
   `Terminate()` forces teardown. The final session `OnClosed` follows owned
   child reaping and endpoint retirement. It reports `closed`, `refused`,
   `incompatible` or `failed`.

Session/view callbacks use one dedicated serialized client sequence per
session, independent of app-side CEF UI. `OnPrepared` can race the start
call's return; use its session argument. Callbacks may reenter, close and
release references. Stream, media, integration, accessibility and
DevTools callbacks each have their own serialized sequence, so marshal app UI work to its
owner. Capture callbacks serialize per binding. A stalled app callback can
delay final notification without preventing forced process teardown.

Use `CefRefPtr` in C++. In C, pass one counted reference for each refptr
argument transferred into the SDK. Each refptr received as a return value
or callback argument must also be released, or retained until the app is
done. Copy borrowed strings before the callback returns and free returned
userfree strings with `cef_string_userfree_free`. Break app-owned handler
cycles. Session, view, document and geometry IDs identify different owners;
an old ID or retained object cannot authorize work on a replacement.
See [guest sessions](guest-sessions.md) for the complete lifecycle.

## Pictures, audio and app services

Use `view->GetStream()` to start an `AlloyGuestStream` with slot and byte
limits and configure viewport DIP, scale and cadence. `OnFrame` supplies a
complete immutable picture lease. Hold separate references for presentation
and recording; final release retires the original slot. CPU frames are
premultiplied BGRA8 in sRGB, readable while retained even after close.
Exhausted credit drops new frames and reports gaps without blocking the
producer or spilling to disk.

For GPU pictures, request an explicit Linux DRM render node with
`AlloyCreateGuestGpuSettings` and check `gpu_pictures` in PREPARED. Test
`GetGpuBuffer()` on every frame. It can be null during GPU recovery or for
a CPU-only session. Close the app-owned FDs returned by `CopyPlaneHandle`
and `CopyAcquireFence`; wait or import the acquire fence before reading.
Each asynchronous GPU consumer must register its release sync_file with
`AddReleaseFence` before dropping its reference. Reuse waits for both the
final reference and every fence. Recovery uses CPU pictures during an outage
and a fresh GPU capture generation if the GPU returns; reaching the crash
limit leaves CPU pictures for the rest of that session. Old leases keep
their original ownership. See [streaming](guest-streaming.md) and
[GPU leases and recovery](guest-media.md).

`view->GetMedia()` supplies `AlloyGuestMedia`. Start it with an explicit
format and capacity for app-only float32 planar PCM. Retained audio packets
remain readable after close; exhaustion and source discontinuities report
gaps or new source generations. The first sample's `GetReferenceTimeUs()`
uses the guest session clock, shared with picture references and interaction
timing. `SynchronizeClock()` reports `guest_us = app_us + offset_us`,
uncertainty and a mapping generation (zero means no mapping). Schedule against
the app playback device's presentation clock; callback arrival is not source
time and the guest has no speaker fallback. `Stop()` ends the capture when nobody
listens, and `Start` begins it again; the clock needs no capture. See
[guest media](guest-media.md).

`view->GetIntegration()` exposes `AlloyGuestIntegration`. Start its handler
for typed clipboard, menus, drag, fullscreen, file and download requests.
The app owns the corresponding native services, responses and output.
Requests remain scoped to their original document; dropping an unanswered
request cancels it, and a stale reply cannot grant access to a replacement.
Missing providers do not fall back to the guest desktop. See
[native integration](guest-integration.md).

`view->GetAccessibility()` exposes `AlloyGuestAccessibility`. Start its
handler for copied semantic snapshots and deltas in root-view DIP. The app
creates native accessible objects with its own transform. Use `Resync()` on
bridge reset and `SendAction()` against the original document, geometry, tree
and node incarnations. The stream interaction feed reports native acceptance
or refusal; acceptance alone does not establish a page effect. See
[guest accessibility](guest-accessibility.md).

`view->GetDevTools()` exposes `AlloyGuestDevTools`, a private DevTools Protocol
channel to the view's page without any port or socket. Commands are checked
against an allowlist inside the guest; input, targets, tracing and host paths
are refused. It stays attached across navigations and keeps nothing after
detach. See [guest DevTools](guest-devtools.md).

`session->SetCertificateHandler()` lets the app decide about certificates that
the guest does not trust, for example for a self-hosted site. Without a handler
new questions are refused. Removing the handler keeps what was accepted; that
ends with the session. See [untrusted certificates](guest-certificates.md).

[Capture](capture.md) (`alloy_capture.h`) uses one app-owned provider for
microphone, camera and display inputs, with `AlloyCaptureBindGuestView` for
guests and `AlloyCaptureBindBrowser` for regular views. It replaces native CEF
media permission hooks for these inputs. A missing binding grants no devices.
[Shared input](shared-input.md) (`alloy_input.h`) routes the app's Linux
keyboard and pointer seat to regular OSR or a guest stream, using current
document/geometry identity for the guest. Alloy does not retain a production
request or interaction log; any app recording is app-owned.

## Linux protection and portability

`AlloyGuestProtection` describes achieved filesystem enforcement, process
coverage, scratch backing, native sandbox and limits. Compare those fields
with app policy before accepting; feature availability is a separate report.

| # | Filesystem level | Meaning on Linux today |
|---|---|---|
| 1 | `unavailable` | No data-write enforcement. The developmental route requires this exact minimum and explicit opt-in, verified RAM scratch and a usable native sandbox. |
| 2 | `named-writers-only` | Vocabulary for redirection of specific writers. Redirection alone does not deny arbitrary writes; the developmental route reports `unavailable`. |
| 3 | `data-writes-denied` | Protected native route: pre-engine Landlock ABI 3 or later, inherited by guest children, with verified private tmpfs. |
| 4 | `read-only-view` | Stronger filesystem boundary; not provided by the current native route. |

Guests use Chromium's native user-namespace sandbox only. There is no setuid
helper or `--no-sandbox` fallback, even for developmental sessions. On Ubuntu
24.04, instantiate `packaging/linux/alloy-guest.apparmor.in` for the exact
installed app, bootstrap and engine paths and load the package-specific
profiles. The app also needs user namespaces because it creates the outer
enclosure. See [Linux protection and packaging](guest-protection-linux.md).

The enclosure provides process lifetime cleanup and private RAM paths for
HOME, XDG, CEF, Fontconfig and other managed writers. Landlock has explicit
device and procfs exceptions; it does not prevent metadata changes, hide
readable files or provide a general IPC firewall. The enclosure has procfs
matched to its PID namespace; remaining `/proc` controls are disclosed and
stronger process-view isolation is post-release ROADMAP 3a. Same-user
inspection can still reach scratch. RAM may swap or hibernate, and app saves,
drivers, kernel facilities and external services fall outside this boundary.
This is not a physical no-disk or a same-user isolation guarantee.

M7 namespace/package entry, Flatpak and strict Snap guest launch are deferred.
The session and typed provider interfaces are portable extension points for
platform launch/protection, frame transport and app-native services such as
accessibility. macOS and Windows need their own backends and verification;
the current guest launcher is Linux-only.

## SDK examples

The minimal [C](../tools/guest_test_support/sdk_examples/guest_settings.c)
and [C++](../tools/guest_test_support/sdk_examples/guest_settings.cc) examples
verify the native API hash, create immutable guest settings and read the
protection request back. The C example uses the generated C ABI; the C++
example uses the generated `libcef_dll_wrapper`. Both link to the matching
`libcef.so`. The examples need no app-side CEF initialization and do not
launch a guest. See [SDK verification](experimental-api.md#sdk-verification)
for the build and run check.

The [DevTools example](../tools/guest_test_support/sdk_examples/guest_devtools.cc)
launches a protected guest, evaluates JavaScript and receives console and
network events. The
[certificates example](../tools/guest_test_support/sdk_examples/guest_certificates.cc)
opens one self-hosted site whose certificate is not trusted.
