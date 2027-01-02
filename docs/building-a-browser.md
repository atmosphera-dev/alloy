<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Building a browser with Alloy 0.3.10

This guide targets the experimental Linux x64 SDK. It covers single-profile
shells such as Wakaba or T1000 and workspace browsers that keep several
accounts open in one window. The app owns the browser chrome, tab routing,
permissions UI and native services.

## Choosing your embedding model

| # | Model | Use it for | What the app wires |
|---|---|---|---|
| 1 | In-process CEF | Persistent accounts or regular tabs with explicit storage modes | `CefInitialize`, a CEF client per browser as needed, and native Alloy-style windows or off-screen rendering (OSR) |
| 2 | Out-of-process `AlloyGuestSession` | Disposable tabs or workspaces that need separate browser-host crash groups and Linux write confinement | Session admission, streamed pictures and PCM, input, and app-native services. Views in one session share one memory-only or stateless context. No app-side `CefInitialize` is required. |
| 3 | Hybrid | Persistent accounts plus disposable, separately confined tabs | Run both in one app and compose regular OSR and guest views in the same window. Each retains its own context, lifecycle and callbacks. |

## Startup and SDK foundation

1. **Ship one matching SDK.** Use `include/`, the wrapper sources in
   `libcef_dll/`, and the matching `lib/` and `Resources/`. For C++ add the
   SDK as a CMake subdirectory and link `Alloy::wrapper`. For C use the
   generated `include/capi/` headers and link `lib/libcef.so`. Follow the
   [SDK layout and sandbox instructions](../tools/sdk_linux/README.md) for
   executable placement and the library search path. Keep `alloy_guest_host`,
   `alloy_guest_engine` and `libcef.so` as siblings for guests, which require
   the Linux user-namespace sandbox.
2. **Gate startup on the ABI.** Select `CEF_API_VERSION=CEF_EXPERIMENTAL`.
   Before any other CEF or Alloy API call, call
   `cef_api_hash(CEF_API_VERSION, 0)` and require a non-null result whose
   string contents equal `CEF_API_HASH_PLATFORM`. Stop on mismatch. Apply
   the same check at any separately hosted CEF subprocess entry.
3. **Start the regular browser, if used.** Call `CefExecuteProcess` at entry
   and return its nonnegative child exit code; otherwise call `CefInitialize`
   on the main thread and stop on failure. Create browsers after
   `OnContextInitialized`. Use `CefRunMessageLoop` or integrate the toolkit
   loop with `external_message_pump`, scheduling main-thread
   `CefDoMessageLoopWork` from `OnScheduleMessagePumpWork`. For OSR, enable
   `CefSettings.windowless_rendering_enabled` and use
   `CefWindowInfo::SetAsWindowless` (which selects Alloy style). For native
   windowed creation, explicitly select `CEF_RUNTIME_STYLE_ALLOY`; if using
   Views, return it from the browser-view and window delegates. Chrome-style
   creation is rejected. Supply an explicit `CefClient` and request context.
4. **Provide and observe local data.** Pass `--alloy-data-dir=/absolute/path`
   before regular startup, or append it for the browser process in
   `CefApp::OnBeforeCommandLineProcessing`. A supplied invalid directory
   fails startup; a valid directory is not proof that its providers are ready.
   Keep the files read-only and stable for the process lifetime. On browser
   UI, register `AlloyObserveDataReadiness` on the initialized context, then
   read `AlloyGetDataReadiness`; report pending, missing or failed filters and
   dictionaries as such. Guests take a read-only path in their settings and
   report their own readiness through `ObserveDataReadiness` and
   `GetDataReadiness` once active. See [data layout](data-directory.md).
5. **Gate optional UI on capability.** Use `AlloyQueryCapability` at startup
   after the hash check (process evidence before CEF initialization; browser
   UI after it). Surface the reported reason when unavailable and use
   readiness snapshots for data-dependent features. A guest needs its own
   negotiated capability report before admission. See the [status API](status-api.md).

## Complete browser wiring checklist

### Profiles and storage

Choose an explicit mode before creating each regular browser. All three
factories accept an optional context handler. For memory and stateless
contexts, wait for `OnRequestContextInitialized` before UI-side setup.

| # | Context factory | Lifecycle |
|---|---|---|
| 1 | `AlloyCreateStatelessRequestContext` | Refuses site storage, even in RAM. `ALLOY_NETWORK_STATE_KEEP` retains managed network working state for the context; `ALLOY_NETWORK_STATE_CUT` rotates it for each new top-level document, including reload and Back/Forward, but not same-document changes. |
| 2 | `AlloyCreateMemoryRequestContext` | Cookies, storage and caches survive in RAM for the context's lifetime. Release all sharing references, including app-held ones, to end the session. |
| 3 | `AlloyCreateEncryptedRequestContext` | On browser UI after `CefInitialize`, queue creation for an explicit unlocked profile. Create tabs only with the context delivered on callback `ALLOY_SETTINGS_OK`. A true return only means queued. |

- **Create, open and lock.** On an app background thread, use
  `AlloyCreateProfile` to create and unlock a new password profile, or use
  `AlloyOpenProfile` and `UnlockWithPassword` (or the original key source)
  to reopen it. This can run before or after `CefInitialize`, but not at the same
  time; failed unlock
  must keep the profile unavailable. On browser UI use `SetAutoLock` with an
   `AlloyProfileLockHandler`. Set it before context creation to see initial
   trigger availability. Feed trusted app activity with
  `NotifyUserActivity`. Alloy itself hears of sleep, screen lock and user switch;
  choose with `SetSystemLockReasons` which of them lock the profile, by default
  all. Where `OnLockTriggersChanged` reports one as missing that should lock,
  supply it with `NotifyLockSignal`. That call always locks, so leave out what
  you did not choose. Wait for successful `OnLocked` before showing a completed lock.
  `LockAsync` is the explicit UI-side lock. Clear app-owned plaintext
  snapshots on lock; unlock requires a new context.
- **Let the user change the password.** Call `ChangePassword` on a background thread
  while the profile is unlocked; pages go on. Tell `ALLOY_PASSWORD_WRONG` apart from
  other failures. After `ALLOY_PASSWORD_UNCERTAIN` lock the profile, open it again and
  try the new password first, then the old one. If somebody saw the old password, say
  that [an old copy still opens with it](encrypted-profiles.md#changing-the-password).
- **Expose site data controls.** `ListSiteRecords`, `DeleteSiteRecord` and
  `DeleteAllSiteRecords` queue on browser UI. Only callback
  `ALLOY_SETTINGS_OK` acknowledges success; a cancelled list is not an
  empty catalogue. Records group by registrable domain (exact host where
  appropriate). Deletion revokes access and retires affected native owners;
  delete-all preserves profile-wide settings and external files. Configure
  persisted decay with `SetDecaySettings` on a background thread. It is
  separate from the runtime idle timer.
- **Set embedded-state scope before the first network document.** On browser
  UI call `AlloySetEmbeddedStateScope` on the initialized context and check
  its result. `per-outer-site` (default) shares temporary state for tabs at
  the same outer site with a 30-second keepalive after the last tab closes;
  `per-tab` retires it at tab close or on leaving the outer site. Neither
  enables stateless storage. Treat considered-first-party exceptions as
  separate [directional policy](embed-list-settings.md).

See [profile modes](profile-modes.md), [encrypted profiles](encrypted-profiles.md)
and [site records](site-records.md) for ownership and completion semantics.

### Network guard, parental policy and app networking

| # | Wire | Browser behavior |
|---|---|---|
| 1 | `AlloyGetTrafficSetting`, `AlloySetTrafficSetting`, `AlloyObserveTrafficSettings` | Read and observe favicon, OpenSearch, DNS prefetch and preconnect preferences on browser UI. Disable editing if `IsManaged()` or if `IsUserModifiable()` is false; handle rejected writes. An enabled preference does not guarantee traffic admission. |
| 2 | `AlloySetBlockEventObserver` | Render transient denials without blocking or waiting in the observer. `GetDroppedBefore()` is the number of notifications dropped before this delivery, not a count of all blocked requests. Product builds keep zero request/block history and write no request or Guard logs. |
| 3 | `AlloyCreateParentalPolicy`, `AlloySetParentalPolicy` | Install additional in-memory denials by traffic class and bare host/registrable domain on the owning context. They cannot grant anything denied by the baseline. An invalid update leaves the prior policy intact. |
| 4 | `AlloyGetEffectiveProtection` | Show current Shields, AdBlock, script, fingerprint, cookie and embedded-state protection. On browser UI pass the owning context and HTTP(S) origin; for document-aware results supply its active browser or exact frame. Treat a null snapshot as unavailable. |

Register on the owning regular context. Choose the ad blocking
mode with `AlloySetAdblockMode`. For guests use ACTIVE session
methods `GetTrafficSettings`, `SetTrafficSetting`, `SetAdblockMode`,
`SetBlockEventObserver` and `SetParentalPolicy`; wait for completion where the API provides it.
Use the guest view's `GetEffectiveProtection` for its protection UI.
See the [Guard API](guard-api.md) and [status API](status-api.md).

Route app-initiated browser fetches and downloads through these two reviewed
regular-profile paths. The [CEF compatibility table](cef-compatibility.md)
marks the old `CefURLRequest::Create` and `CefBrowserHost::StartDownload`
entry points as removed.

- On browser UI, pass an explicit context to `AlloyCreateAppRequest` with
  `ALLOY_APP_REQUEST_PURPOSE_ADBLOCK_SUBSCRIPTION` for filter subscriptions
  or `ALLOY_APP_REQUEST_PURPOSE_EMBEDDER_ASSET` for app resources. Requests
  have no ambient credentials or HTTP cache. Keep the handle, copy borrowed
  `OnData` bytes if retaining them, and check network error and HTTP status
  separately in `OnComplete`.
- Use `AlloyStartAppDownload` on the owning regular browser host with
  `ALLOY_APP_REQUEST_PURPOSE_APP_DOWNLOAD`. True means queued; follow the
  save/progress flow through `CefDownloadHandler`. Redirects, retries and
  continuations are still guarded. Page-owned downloads and guest file sinks
  retain their own entry points. See [app networking](app-network.md).

### Rendering and shared input

- **Regular OSR:** Supply `CefRenderHandler`, a nonempty `GetViewRect` and
  screen scale. Copy the `OnPaint` pixels you need beyond the callback and
  composite the separate popup surface in its reported bounds. Notify
  `WasResized` when the view changes size. On Linux with
  `--ozone-platform=headless` and `--alloy-headless-render-node=/dev/dri/renderDN`,
  bind the browser with `AlloyBindBrowserGpuFrames` to receive retainable
  `AlloyGpuBuffer` DMA-BUF or CPU fallback frames covering `PET_VIEW` and
  `PET_POPUP`. See [regular-view GPU frames](regular-gpu-frames.md).
- **Guest admission:** Use `AlloyCreateGuestSettings` for memory or stateless
  mode and the minimum protection (or `AlloyCreateGuestGpuSettings` to request
  a DRM render node). Pass the settings to `AlloyStartGuestSession`. In
  `OnPrepared`, use the session argument; the callback can race the start
  call's return. Inspect achieved `AlloyGuestProtection` (filesystem, process
  coverage, scratch, sandbox and limits) separately from `AlloyGuestCapabilities`.
  Check required features, including `gpu_pictures` if GPU is mandatory, then
  call `Accept()` or `Close()`. Wait for `OnStateChanged` reporting `ACTIVE`
  before `CreateView`; attach endpoints in `OnReady` before `Navigate`.
- **Guest toolbar:** Connect the buttons to the view's `GoBack`, `GoForward`,
  `Reload` and `Stop`, and draw the address and button states from
  `OnNavigationStateChanged`. Do not keep a second history in the app. See
  [navigation controls](guest-sessions.md#navigation-controls).
- **Guest pictures:** Start `AlloyGuestStream` with bounded frame slots and
  bytes, then configure DIP size, scale and cadence. Full credit drops new
  frames rather than blocking or spilling to disk. Check `GetGpuBuffer()`
  on **every** `AlloyGuestFrame`, including after GPU recovery. Null means
  CPU: read the premultiplied BGRA8 pixels using `ReadPixels` and the reported
  stride. For GPU, wait on or import the acquire fence before reading. Close
  the duplicated plane and acquire FDs from `CopyPlaneHandle` and
  `CopyAcquireFence` when done. Each asynchronous consumer must register its
  release sync_file with `AddReleaseFence` before dropping its reference;
  it still owns that FD. If registration fails, retain the lease until GPU
  use is complete. See [guest streaming](guest-streaming.md) and
  [GPU and media leases](guest-media.md).
- **Guest playback:** Start `AlloyGuestMedia` with a validated format (use
  48 kHz planar float32 PCM for an app mixer), bounded slots and bytes.
  `SynchronizeClock()` and `OnClockSample` map session time to app monotonic
  time: `guest_us = app_us + offset_us`. Schedule from packet reference
  timestamps and the playback device clock, not callback arrival. Handle
  gaps and new generations; generation zero is not a valid mapping. The
  guest has no native speaker output. Call `Stop()` when nobody listens; use
  `Attach` instead of `Start` if you only need the clock.
- **Guest native services:** Start `AlloyGuestIntegration` for menus,
  clipboard, drag, fullscreen, file pickers and download sinks. Start
  `AlloyGuestAccessibility` for semantic updates; map bounds to the app UI,
  use `Resync()` on bridge reset, `Pause()` and `Resume()` around times in which
  nobody reads the tree, and send actions against the original
  document, geometry, tree and node. The app creates native accessible
  objects. Session and view lifecycle callbacks share a sequence; stream,
  media, integration, accessibility and DevTools each have their own. Marshal work to
  the app's UI owner.
- **Guest DevTools:** Start `AlloyGuestDevTools` before `Navigate` to inspect
  a page from the app's own developer tools: console, DOM and CSS, screenshots
  and live network events. There is no listener or bundled frontend, and input
  still goes through the seat. See [guest DevTools](guest-devtools.md).
- **Untrusted certificates:** A guest refuses them. Call `SetCertificateHandler`
  before `CreateView` to decide by name, address and fingerprint, for example for
  a self-hosted site. See [untrusted certificates](guest-certificates.md).
- **Shared seat:** Use one `AlloyInputSeat` per physical seat. Hit-test the
  presented surface and use its DIP coordinates. Create one input target
  per presented epoch via `AlloyCreateBrowserInputTarget` on CEF UI or
  `AlloyCreateGuestInputTarget` from the presented stream/frame. `Retire()`
  before replacing a regular target on navigation, resize, popup change or
  close, or when a guest target's document/geometry changes or it closes.
  Serialize seat events on one app sequence. Schedule the monotonic
  `GetRepeatDeadlineUs()` and feed `AlloyInputRepeatTick` with the actual
  wake time and a null target. Do not double-dispatch through low-level
  input. See [shared input](shared-input.md).

### Inspecting regular views

An app can build its own page inspector for regular views, in stateless,
memory and encrypted contexts. Send Chrome DevTools Protocol commands with
`CefBrowserHost::SendDevToolsMessage` and read replies and events in
`CefDevToolsMessageObserver::OnDevToolsMessage`. Register the observer with
`AddDevToolsMessageObserver` and keep the returned registration. This needs no
`remote_debugging_port`, and the app then listens on no TCP port.

`tools/regular_devtools_probe.py` tests these uses in all three modes:

| # | Use | Commands and events |
|---|---|---|
| 1 | Whole tree, with open and closed shadow roots | `DOM.getDocument` with `depth: -1` and `pierce: true` |
| 2 | Element at a point | `DOM.getNodeForLocation`, in CSS pixels of the document: add the scroll offset to a position in the view |
| 3 | Box of an element | `DOM.getBoxModel`; its border matches `getBoundingClientRect`, also scrolled and zoomed |
| 4 | Edit a style rule and take it back | `CSS.setStyleTexts`, then `DOM.undo`. Call `DOM.markUndoableState` before the edit |
| 5 | Script in a private world that reports to the app | `Runtime.addBinding` with `executionContextName`, `Page.addScriptToEvaluateOnNewDocument` with `worldName`. The page sees neither |
| 6 | Follow changes of the tree | `DOM.childNodeInserted`, `DOM.childNodeRemoved`, `DOM.attributeModified`, `DOM.documentUpdated` |

- Node ids belong to the last `DOM.getDocument`. Calling it again starts over:
  the old ids end, and child events come only for nodes whose children were
  requested again.
- The session and its enabled domains stay through navigation, also to another
  site. Private-world scripts and bindings stay too; request the tree again
  after `DOM.documentUpdated`.
- Closing the view, locking the profile or deleting the site's record ends the
  session. `OnDevToolsAgentDetached` is then the observer's last callback, and
  unanswered commands get no reply.
- `Network.enable` starts the network events. Bodies come on request, by the
  event's `requestId`: `Network.getRequestPostData` and
  `Network.getResponseBody`. Alloy writes none of this to disk; the app owns
  what it received.

For guest views use [guest DevTools](guest-devtools.md) instead.

### Unified media capture

Use one app capture provider implementation and shared device/portal service
for microphone, camera and display. Use per-binding `AlloyCaptureProvider`
handlers carrying the view owner; callbacks serialize per binding, not
across views. Bind each regular browser with `AlloyCaptureBindBrowser` and
each supported guest view with `AlloyCaptureBindGuestView`; bind popups
explicitly. `OnRequestMediaAccessPermission` does not handle these inputs.
An unbound view gets no capture devices.

Publish each microphone/camera catalog with `SetDevices`; changes visible to
granted documents fire `devicechange`. In `OnCaptureRequest`, use the
requesting and embedding origins and the original document. Answer with
`Allow` or `Deny`; mic and camera grants are scoped to the document, binding
and device. Always prompt with the app's display picker for display capture.
Close cancelled prompts, honor revocation and release devices on stream end.

For Chromium APM echo cancellation, share one `AlloyPlayoutReference` per
app output device across its bindings via `SetPlayoutReference`. Feed the
actual audible mix as 48 kHz interleaved float32 PCM, with the monotonic time
the first sample will be heard. Reset on output-device change. This is the
microphone echo reference, not display audio. Regular views using native
playback can keep their native reference by leaving the app reference unset.
See [capture](capture.md) for device formats, stream startup and lifetime.

### Browser shell essentials and clean shutdown

Wire these regular handlers through the browser's `CefClient`. Render the
address, navigation state and permissions in app chrome. Drive the active tab
with main-frame `LoadURL` and browser `GoBack`, `GoForward`, `Reload` and
`StopLoad`. Chrome's settings and browser UI are unavailable.

| # | Handler | App responsibility |
|---|---|---|
| 1 | `CefLifeSpanHandler` | Attach views on `OnAfterCreated`; route supported Alloy popups into windows or tabs in `OnBeforePopup`. Release the browser in `OnBeforeClose`. |
| 2 | `CefRequestHandler` | Apply navigation policy in `OnBeforeBrowse`, and present recovery when `OnRenderProcessTerminated` reports a renderer exit. |
| 3 | `CefDisplayHandler`, `CefLoadHandler` | Use main-frame address changes, title, load state and load errors to keep the owning tab and toolbar current. |
| 4 | `CefDownloadHandler` | Choose the save destination with `OnBeforeDownload`; show progress, interruption and cancellation via `OnDownloadUpdated`. A download ends with the view that started it, so keep that view open until it completes. Alloy shows no download UI. See [Downloads that wait for your app](#downloads-that-wait-for-your-app). |
| 5 | `CefContextMenuHandler`, `CefDialogHandler` | Present context menus and mediate file selection and uploads in the owning view. |
| 6 | `CefKeyboardHandler` | Handle browser shortcuts without swallowing ordinary page input or feeding duplicate events. |
| 7 | `CefJSDialogHandler`, `CefPermissionHandler` | Present script dialogs, unload confirmation and supported non-capture web permission prompts. See [Permission questions](#permission-questions). |

On shutdown, stop admitting new work and detach input, capture and app
requests. For regular browsers call `CloseBrowser(false)` and keep the CEF
pump going through every `OnBeforeClose`; unload can delay or cancel close.
Drain outstanding callbacks, finish any profile locks and release owned
handles before `CefShutdown` on the main thread. For each guest explicitly
call `Close()` and wait for the session `OnClosed` after endpoints retire and
children are reaped. Escalate to `Terminate()` only if unload hangs; Alloy
chooses no timeout. In a hybrid app drain both lifecycles before app exit.
See the [133-entry CEF boundary](cef-compatibility.md) and [guest mode](guest-mode.md).

#### Permission questions

`OnShowPermissionPrompt` is asked on every platform, also with
`--ozone-platform=headless`. Return true and call `Continue`, now or later.

- **A question that you took must be answered.** Until then the page waits, and
  so do all later questions of that view.
- Without a `CefPermissionHandler`, or if you return false, the answer is
  `CEF_PERMISSION_RESULT_IGNORE` at once: nothing is granted and no refusal is
  stored for the site. After you returned false four times for the same question,
  Chromium stops asking on behalf of that site for a while.
- `ACCEPT` and `DENY` are stored as the site's setting. `SetContentSetting` with
  `CEF_CONTENT_SETTING_VALUE_DEFAULT` on the request context takes one back.
- `CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS` comes when a page starts a second
  download without another click. After a refusal, or `IGNORE`, the view refuses
  the downloads of that site until your app navigates it.

#### Downloads that wait for your app

Until you answer `OnBeforeDownload`, the download has no file. The browser holds
at most about 2 MB of it in memory, and the network buffers of the system some
more, so a small file arrives completely and a large one stops. `GetReceivedBytes`
stays 0, `GetTotalBytes` is what the server announced.

- The file is created at the place that you give to `Continue`.
- You are asked once per download. It is not asked again when Chromium continues
  it after a lost connection, but it is if its place failed, for example because
  the disk is full.
- `Pause` before your answer takes effect with the answer.
- A connection that is lost while the question is open is reported after the
  answer, when Chromium's own attempts to go on have failed as well. Servers may
  give up on a large file if the answer takes long.
- Large downloads with open questions hold up others from the same site. Over
  HTTP/2, a site has one connection, and it stops when about 15 MB on it wait:
  with three large downloads also its pages stop loading. Over HTTP/1.1 the
  seventh one is not offered before another is answered, and pages go on. So ask
  soon, or answer at once with a place of your own and move the file later.

## Building a multi-tenant / multi-account browser

**One tenant = one explicit isolated context.** Work, Personal and Client can
all be signed into the same Slack origin in one window. Give each a stable
app tenant ID and a regular context or guest session of its own. Tabs share
only within that tenant. A shared CEF context is an alias for the same
owner; passing `nullptr` during CEF browser creation uses the global context.

| # | Same-window architecture | Persistence and isolation |
|---|---|---|
| A | Parallel encrypted in-process contexts | One profile directory per account, shared browser host and OS UID |
| B | Parallel protected guest sessions | One memory-only or stateless context and separate browser process group per account, with achieved Landlock write confinement |
| C | Hybrid regular OSR and guests | Encrypted accounts [stay signed in](profile-modes.md#what-an-encrypted-profile-keeps), unless a site relies on a session cookie alone; untrusted external links open in disposable, separately confined tabs |

### A. Parallel encrypted contexts

Keep a directory and `AlloyProfile` per tenant. Create each context with
`AlloyCreateEncryptedRequestContext` and keep the tenant's tabs, Chromium
storage partitions, cookies, caches, site records and Guard policy with that
profile. Custom filters and considered-first-party exceptions also stay with
that owner. A sidebar selection changes the presented OSR surface; it never
changes a browser's context.

For one unlock prompt, implement `AlloyKeySource` with an app-owned master
unlock. Pass a provider configured for that tenant to
`AlloyCreateProfileWithKeySource` and later `UnlockWithKeySource`. In
`DeriveKey`, use a standard KDF from a vetted library with the high-entropy
master secret, the stable tenant ID as domain-separated context and the
profile's supplied salt. Fill the borrowed 32-byte KEK buffer; never retain
it. Alloy wraps a separate random profile key for each tenant. Each profile
can `LockAsync` independently; the app owns clearing master secret and key
copies. If the master secret remains available, the app can rederive every
tenant KEK, so an engine lock is not a new master authentication boundary.
See [key sources](profile-key-sources.md).

Keep the context and page alive for background WebSockets and workspace
events. Use `WasHidden(true)` for fully hidden OSR views to stop painting,
or reduce the cap with `SetWindowlessFrameRate` for visible previews. Call
`WasHidden(false)` when shown. Hidden-page scheduling and workspace behavior
can affect liveness; show badge/notification state per tenant and handle
reconnects.
For true idle hibernation, stop tenant work and `LockAsync`, then wait for
success and discard retired handles. Restore by unlocking and creating a
fresh context and browser, then reopening saved destinations. Live sockets
and original documents do not survive this transition.

### B. Parallel guest sessions

Start and accept one `AlloyGuestSession` per tenant. For write confinement
require `data-writes-denied` and verify the full achieved report. Each
protected Linux session has a separate browser process group, inherited
Landlock and private RAM-backed scratch. It has no persistent profile root;
RAM may swap, and deliberate app saves can reach disk. See the
[Linux guest boundary](guest-protection-linux.md).

Composite each pane's DMA-BUF or CPU pictures into the same app window.
Route input from the shared seat through each pane's
`AlloyCreateGuestInputTarget` target. Map each session's 48 kHz PCM onto the
app playback timeline independently, apply per-tenant mute/volume, then feed
the final mix sent to the device into `AlloyPlayoutReference` for echo
cancellation. A browser-host crash ends only its session; reset that pane's
state and offer a fresh session. Closing a memory guest loses its login state.

### C. Hybrid accounts and disposable tabs

Keep Work and Personal in encrypted OSR contexts and route untrusted
external navigation to a new guest in the same tab strip. Pass only the
approved destination, not the account's cookies, opener, grants or
credentials. Never fall back to the account's context when guest admission
fails. Present the guest's protection status and use its own session
controls while the account panes remain live.

### Multi-tenant invariants and pitfalls

1. **Keep opener affinity.** Resolve every creation request from its stored
   tenant, never the currently selected tab. In `OnBeforePopup`, allow an
   OAuth/login child to stay in its opener's context, with a tenant-bound
   client; preserve the native popup when the flow needs its opener. For an
   approved external handoff, cancel the original and explicitly launch
   the destination in the selected guest or tenant. A guest `OnWindowOpen`
   offers a real child in that same session: attach it there or deny it.
2. **Key app state and permissions by `(tenant_id, origin)`.** Also bind
   live approvals to the original view/document and generation where
   applicable. Tag capture grants, transient block notices, downloads and
   destination choices with that owner; do not guess an origin from a
   host-only Guard event. Bind `AlloyCreateAppRequest` to the regular tenant's
   context. Use guest clipboard/drag providers to enforce cross-tenant data
   loss prevention, checking source and destination before transferring
   bytes or file capabilities.
3. **Hand off input explicitly.** Feed
   `AlloyInputFocus(source, now_us, false, capture_lost)` to the old target
   before feeding focus to the new one; set `capture_lost` if capture ended.
   Call `Retire()` on view close or tenant lock. Do not replay queued input
   into a replacement view.
4. **Choose embed scope per regular tenant.** Apply `AlloySetEmbeddedStateScope`
   before the first network document, independently for each context.
   `per-outer-site` sharing stays within that context; use `per-tab` when
   temporary embeds should also be separate between its tabs. This setter
   takes a regular request context; guest sessions do not expose one.
5. **Share lists, not policy.** Point regular startup and guest settings at
   the shared read-only data, if desired. In regular tenants target
   `AlloySetAdBlockCustomFilters`, `AlloySetAdblockMode`, `AlloySetTrafficSetting`,
   `AlloySetParentalPolicy` and `AlloySetFirstPartyEmbeds` at the explicit
   owner. Wait for the embed-list callback to acknowledge publication;
   a custom-filter setter's success is not readiness. Apply guest policy via
   its own available session methods; reapply in-memory denials on recreation.
6. **Budget across all tenants.** Cap visible OSR work, hibernate truly idle
   encrypted tenants, and budget guest picture/audio slots and bytes across
   sessions, including retained resize generations. A shared
   `/dev/dri/renderDN` is a shared resource. Release each `AlloyGuestFrame`
   promptly after its consumers are done; holding old frames consumes credit
   even when a tab is hidden.
7. **Disclose the actual boundary.** Regular contexts isolate browser state
   but share the browser-process crash domain and OS UID. Use protected guest
   sessions for separate crash groups and their documented write boundary,
   or separate app processes with OS confinement when a stronger boundary is
   required. Guests do not hide all readable files or isolate all same-user
   access. The app owns audio mixing, mute badges, notifications and
   custom-scheme deep-link routing; none should consult the focused tab to
   decide which tenant owns a pending action.
