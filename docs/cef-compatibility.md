<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# CEF compatibility in Alloy 0.3.7-beta.1

This table covers all 133 exceptions in the CEF API surface survey. The row
numbers match the survey. It describes the Linux SDK. CEF API version numbers
identify header layouts; they do not imply binary compatibility with stock CEF.
Use headers and a library from the same Alloy SDK and check `cef_api_hash`.

The SDK omits `cef_component_updater.h`, `cef_media_router.h`,
`cef_urlrequest.h`, `cef_server.h`, `cef_command_handler.h`, and
`cef_crash_util.h`, with their C equivalents. `CefServerHandler` was declared
in `cef_server.h`. `cef_trace.h` retains the trace-time clock.

- **Removed:** The listed declaration is outside the public SDK. The table
  names the Alloy API where there is one.
- **Retained with Alloy qualification:** The API remains available subject to
  the behavior in the table.
- **Runtime-curtailed:** The declaration, setting, or value remains, but the
  indicated mode or backend is unavailable.

## Component updates, casting, and crash uploads

| # | Surveyed API or setting | Disposition | Alloy behavior or replacement |
|---|---|---|---|
| 1 | `CefComponentUpdater::GetComponentUpdater` | Removed | Use `AlloyGetDataReadiness` for installed data providers. |
| 2 | `CefComponentUpdater::GetComponentCount` | Removed | Query the provider IDs in `alloy_status.h` individually; no component count. |
| 3 | `CefComponentUpdater::GetComponents` | Removed | Query data providers through `alloy_status.h`; no component registry. |
| 4 | `CefComponentUpdater::GetComponentByID` | Removed | Query a specific installed data provider with `AlloyGetDataReadiness`. |
| 5 | `CefComponentUpdater::Update` | Removed | No online component updater. Supply data through the [data directory](data-directory.md). |
| 6 | `CefComponentUpdateCallback::OnComplete` | Removed | `AlloyObserveDataReadiness` reports local provider state changes. |
| 7 | `CefComponent::GetVersion` | Removed | Data readiness can report the generation for a provider; there is no universal component version. |
| 8 | `CefComponent::GetState` | Removed | Use `AlloyGetDataReadiness` for the state of an installed data provider. |
| 9 | `CefLoadCRLSetsFile` | Retained with Alloy qualification | Explicit local file load; no automatic update or bundled current CRLSet guarantee. |
| 10 | `CefMediaRouter::GetGlobalMediaRouter` | Removed | No Alloy casting API. |
| 11 | `CefRequestContext::GetMediaRouter` | Removed | Contexts cannot enable casting. |
| 12 | `CefMediaRouter::AddObserver` | Removed | No replacement casting observer. |
| 13 | `CefMediaRouter::NotifyCurrentSinks` | Removed | Device discovery unavailable. |
| 14 | `CefMediaObserver::OnSinks` | Removed | No discovered sinks. |
| 15 | `CefMediaRouter::NotifyCurrentRoutes` | Removed | No casting routes. |
| 16 | `CefMediaObserver::OnRoutes` | Removed | No route list callback. |
| 17 | `CefMediaRouter::CreateRoute` | Removed | No casting transport. |
| 18 | `CefMediaRouteCreateCallback::OnMediaRouteCreateFinished` | Removed | No route creation callback. |
| 19 | `CefMediaRoute` | Removed | No route object. |
| 20 | `CefMediaRoute::SendRouteMessage` | Removed | No route messaging. |
| 21 | `CefMediaRoute::Terminate` | Removed | No casting route to terminate. |
| 22 | `CefMediaObserver::OnRouteStateChanged` | Removed | No route lifecycle callbacks. |
| 23 | `CefMediaObserver::OnRouteMessageReceived` | Removed | No route message callbacks. |
| 24 | `CefMediaSink` | Removed | No sink object or device discovery. |
| 25 | `CefMediaSinkDeviceInfoCallback` | Removed | No sink metadata query. |
| 26 | `CefCrashReportingEnabled` | Removed | No public Alloy crash reporting API. Private verification diagnostics do not enable uploads. |
| 27 | `CefSetCrashKeyValue` | Removed | No public Alloy crash-key API. |
| 28 | `crash_reporter.cfg.ServerURL` | Runtime-curtailed | No crash uploads, regardless of URL. |
| 29 | `crash_reporter.cfg.RateLimitEnabled` | Runtime-curtailed | No uploads to rate-limit. |
| 30 | `crash_reporter.cfg.MaxUploadsPerDay` | Runtime-curtailed | No uploads to count. |
| 31 | `crash_reporter.cfg.BrowserCrashForwardingEnabled` | Runtime-curtailed | macOS-only option; not available on Linux. |

## Requests, downloads, icons, and DevTools

See [app requests and downloads](app-network.md) and [guard events and traffic
settings](guard-api.md) for Alloy's app-owned networking and policy APIs.

| # | Surveyed API or setting | Disposition | Alloy behavior or replacement |
|---|---|---|---|
| 32 | `CefURLRequest::Create` | Removed | Use `AlloyCreateAppRequest` with a declared purpose and an explicit request context. |
| 33 | `CefFrame::CreateURLRequest` | Removed | Use `AlloyCreateAppRequest` for app I/O. Frame navigation remains page traffic. |
| 34 | `CefURLRequestClient::OnRequestComplete` | Removed | Use `AlloyAppRequestClient::OnComplete` for app request completion. |
| 35 | `CefURLRequest::GetRequestError` | Removed | Read the error from the app request completion result; use guard events for policy context. |
| 36 | `CefRequestContext::ResolveHost` | Retained with Alloy qualification | Standalone resolution requires the DNS-prefetch setting; page-owned resolution is separate. |
| 37 | `CefResolveCallback::OnResolveCompleted` | Retained with Alloy qualification | Reports `ERR_NETWORK_ACCESS_DENIED` with no addresses when standalone resolution is denied. |
| 38 | `CefPreferenceManager::SetPreference("proxy", ...)` | Retained with Alloy qualification | Fixed proxy configuration keeps the underlying page owner. Remote PAC and WPAD traffic remain denied. |
| 39 | `CefRequestHandler::GetAuthCredentials` | Retained with Alloy qualification | Handles authentication on admitted requests; cannot authorize PAC, WPAD, or another denied path. |
| 40 | `CefURLRequestClient::GetAuthCredentials` | Removed | No app-request credential challenge callback. The page authentication callback remains. |
| 41 | `CefResourceRequestHandler::OnBeforeResourceLoad` | Retained with Alloy qualification | Continuing here is still subject to Shields and the guard. |
| 42 | `CefResourceRequestHandler::OnResourceLoadComplete` | Retained with Alloy qualification | Can report policy failure; use transient guard events for available class and reason. |
| 43 | `CefLoadHandler::OnLoadError` | Retained with Alloy qualification | Guard denial and Shields blocking have distinct errors. Load callbacks do not cover all native denials. |
| 44 | `CefResourceRequestHandler::OnProtocolExecution` | Retained with Alloy qualification | External applications operate outside Alloy's network policy. |
| 45 | `CefServer::CreateServer` | Removed | No Alloy HTTP/WebSocket server facade. |
| 46 | `CefLaunchProcess` | Removed | No general Alloy process launcher. Guest sessions manage their own engine processes. |
| 47 | `CefBrowserHost::StartDownload` | Removed | Use `AlloyStartAppDownload` with the app download purpose. Page downloads keep their normal lifecycle. |
| 48 | `CefDownloadItemCallback::Resume` | Retained with Alloy qualification | Resumed traffic must retain a valid page or declared app download owner. |
| 49 | `CefDownloadHandler::OnDownloadUpdated` | Retained with Alloy qualification | Reports lifecycle changes, including interruptions. A loss while `OnBeforeDownload` is unanswered is reported after the answer. Valid owners can continue and fetch ranges under guard policy. |
| 50 | `CefDownloadItem::GetInterruptReason` | Retained with Alloy qualification | Returns a download interruption reason; consult guard events for policy details when available. |
| 51 | `CefDownloadHandler::OnBeforeDownload` | Retained with Alloy qualification | Supply the download destination or use the appropriate guest sink. Nothing is written and little is received before the answer. Asked once per download, and again only if its place failed. Alloy does not provide Chrome's default download UI. |
| 52 | `CefClient::GetDownloadHandler` | Retained with Alloy qualification | An OSR embedder must supply a handler to accept the download. |
| 53 | `CefBrowserHost::DownloadImage` | Retained with Alloy qualification | Favicon loads obey the favicon setting. Ordinary image loads retain page ownership. |
| 54 | `CefDownloadImageCallback::OnDownloadImageFinished` | Retained with Alloy qualification | Denied favicon fetches yield no decoded image; no particular HTTP status is guaranteed. |
| 55 | `CefDisplayHandler::OnFaviconURLChange` | Retained with Alloy qualification | Candidate URL notification does not prove an icon was fetched. Automatic fetches obey the favicon setting. |
| 56 | `CefBrowserHost::ShowDevTools` | Removed | Build the debugger UI in the embedder using the retained CDP transport, or [guest DevTools](guest-devtools.md) for guest views. |
| 57 | `CefBrowserHost::SendDevToolsMessage` | Retained with Alloy qualification | CDP works without the Chrome frontend and without a debugging port, in stateless, memory and encrypted contexts. See [inspecting regular views](building-a-browser.md#inspecting-regular-views) for what is tested. Dedicated remote resource loads stay guarded. Network events, and bodies on request, go live to the app; Alloy records none. Guest views use `AlloyGuestDevTools::SendMessage`. |
| 58 | `CefBrowserHost::ExecuteDevToolsMethod` | Retained with Alloy qualification | Uses the same session as `SendDevToolsMessage`, in the same three modes. Successful dispatch does not imply the method's network or recording operation is allowed. Guest views use `AlloyGuestDevTools`, which refuses methods outside its allowlist. |
| 59 | `CefSettings.remote_debugging_port` | Retained with Alloy qualification | Explicit regular-engine CDP listener. Guest mode has no listener; its [private channel](guest-devtools.md) needs none. |

## Preferences, profiles, permissions, and spelling

| # | Surveyed API or setting | Disposition | Alloy behavior or replacement |
|---|---|---|---|
| 60 | `CefPreferenceManager::GetChromeVariationsAsSwitches` | Removed | No variations export API; ordinary preference and command-line APIs remain. |
| 61 | `CefPreferenceManager::GetChromeVariationsAsStrings` | Removed | No variations export API. |
| 62 | `CefPreferenceManager::HasPreference` | Retained with Alloy qualification | Alloy's registered keys differ from stock Chrome/Brave; a key is not proof of an available backend. |
| 63 | `CefPreferenceManager::GetPreference` | Retained with Alloy qualification | Reads effective values. Stored preferences cannot restore removed functionality. |
| 64 | `CefPreferenceManager::GetAllPreferences` | Retained with Alloy qualification | Enumerates registered preferences, not available capabilities. Use `AlloyQueryCapability` for supported capability IDs. |
| 65 | `CefPreferenceManager::CanSetPreference` | Retained with Alloy qualification | Checks user modifiability, not network admission. |
| 66 | `CefPreferenceManager::SetPreference` | Retained with Alloy qualification | Unknown and managed keys cannot be written; changing a pref does not bypass the guard. |
| 67 | `SetPreference("alloy.favicons_enabled", bool)` | Retained with Alloy qualification | Default on. Use `ALLOY_TRAFFIC_SETTING_FAVICONS` through `alloy_guard.h` for typed access and managed state. |
| 68 | `SetPreference("alloy.open_search_enabled", bool)` | Retained with Alloy qualification | Default off. Use `ALLOY_TRAFFIC_SETTING_OPEN_SEARCH` for the search-description fetch setting. |
| 69 | `SetPreference("alloy.dns_prefetch_enabled", bool)` | Retained with Alloy qualification | Default off. Use `ALLOY_TRAFFIC_SETTING_DNS_PREFETCH`; also gates standalone `ResolveHost`. |
| 70 | `SetPreference("alloy.preconnect_enabled", bool)` | Retained with Alloy qualification | Default off. Use `ALLOY_TRAFFIC_SETTING_PRECONNECT` for speculative connections. |
| 71 | `CefPreferenceManager::AddPreferenceObserver` | Retained with Alloy qualification | Generic preference changes remain observable. Use `AlloyObserveTrafficSettings` for typed state. |
| 72 | `CefRequestContext::CreateContext(settings, handler)` | Retained with Alloy qualification | The backing profile owns policy and traffic settings. Creating a context does not bypass them. |
| 73 | `CefRequestContext::CreateContext(other, handler)` | Retained with Alloy qualification | Shares backing state and policy, not just cookies. Use a separate context for independent policy. |
| 74 | `CefSettings.cache_path` | Retained with Alloy qualification | Selects persistent or in-memory global profile state; the installation root still has its own role. |
| 75 | `CefSettings.root_cache_path` | Retained with Alloy qualification | Installation/profile root; product builds do not write guard logs. |
| 76 | `CefRequestContextSettings.cache_path` | Retained with Alloy qualification | Contexts sharing a cache path share the backing profile configuration. |
| 77 | `CefSettings.persist_session_cookies` | Retained with Alloy qualification | Eligible ordinary session cookies can persist; ephemeral third-party stores do not. |
| 78 | `CefRequestContextSettings.persist_session_cookies` | Retained with Alloy qualification | Same ordinary-store restriction; ignored for empty or global-matching cache paths. |
| 79 | `CefCookieManager::VisitAllCookies` | Retained with Alloy qualification | Does not enumerate every top-frame-keyed ephemeral store. |
| 80 | `CefCookieManager::VisitUrlCookies` | Retained with Alloy qualification | A URL does not select a top-frame-keyed ephemeral store. |
| 81 | `CefCookieManager::SetCookie` | Retained with Alloy qualification | Main-store success does not imply a shielded third-party frame can access the cookie. |
| 82 | `CefCookieManager::DeleteCookies` | Retained with Alloy qualification | Matching ephemeral cookies are also deleted; the callback count does not aggregate every store. |
| 83 | `CefCookieManager::FlushStore` | Retained with Alloy qualification | Flushes persistent backing only. Ephemeral stores remain in memory. |
| 84 | `CefCookieAccessFilter::CanSendCookie` | Retained with Alloy qualification | Allowing a cookie does not override content settings, Shields, or store selection. |
| 85 | `CefCookieAccessFilter::CanSaveCookie` | Retained with Alloy qualification | Allowing a save does not select a persistent store or override Shields. |
| 86 | `CefRequestContext::SetContentSetting` | Retained with Alloy qualification | Web permissions cannot grant a denied network class or restore local discovery. |
| 87 | `CefRequestContext::SetWebsiteSetting` | Retained with Alloy qualification | A stored setting does not supply a missing service or local phishing provider. |
| 88 | `CefPermissionHandler::OnRequestMediaAccessPermission` | Runtime-curtailed | Does not grant native mic/camera access or replace display capture policy. Use the shared [capture API](capture.md). |
| 89 | `CefMediaAccessCallback::Continue` | Runtime-curtailed | Cannot bypass provider-only capture; WebRTC traffic and local discovery are governed separately. |
| 90 | `CefPermissionHandler::OnShowPermissionPrompt` | Retained with Alloy qualification | Asked on every platform, also `headless`. OSR has no default Chrome prompt: without a handler, or if it returns false, the answer is `IGNORE` at once. A grant cannot restore missing services or override the guard. |
| 91 | `CefPermissionPromptCallback::Continue` | Retained with Alloy qualification | Resolves web permission only; it cannot enable multicast discovery or admit denied traffic. |
| 92 | `CEF_CONTENT_SETTING_TYPE_BACKGROUND_FETCH` | Runtime-curtailed | Enum retained; granting it cannot admit Background Fetch service traffic. |
| 93 | `CEF_CONTENT_SETTING_TYPE_DIRECT_SOCKETS` | Runtime-curtailed | Enum retained; permission does not admit the raw-socket service owner. |
| 94 | `CEF_CONTENT_SETTING_TYPE_SAFE_BROWSING_URL_CHECK_DATA` | Runtime-curtailed | Metadata selector retained; no online list update or implied local phishing provider. |
| 95 | `CefBrowserHost::ReplaceMisspelling` | Retained with Alloy qualification | Spelling depends on local dictionaries; no remote language download. |
| 96 | `CefContextMenuParams::GetDictionarySuggestions` | Retained with Alloy qualification | Suggestions depend on installed dictionaries for the configured language. |

## Diagnostics

| # | Surveyed API or setting | Disposition | Alloy behavior or replacement |
|---|---|---|---|
| 97 | `CefSettings.log_file` | Runtime-curtailed | Retained for layout and verify use; cannot enable product logging. |
| 98 | `CefSettings.log_severity` | Runtime-curtailed | Retained for layout and verify use; cannot re-enable product log sinks. |
| 99 | `CefSettings.log_items` | Runtime-curtailed | Retained for layout and verify use; cannot enable a product log by selecting fields. |
| 100 | `CefDisplayHandler::OnConsoleMessage` | Retained with Alloy qualification | Transient console callbacks remain; normal product console log fallback is disabled. Guest views report console events through [guest DevTools](guest-devtools.md). |
| 101 | `CefBeginTracing` | Removed | No public CEF trace recording API. Verification instrumentation is internal. |
| 102 | `CefEndTracing` | Removed | No public trace-file export API. `CefNowFromSystemTraceTime` remains a clock utility. |
| 103 | `LOG` | Runtime-curtailed | Wrapper macro remains; normal product log sinks are disabled. Fatal handling remains. |
| 104 | `TRACE_EVENT*` | Retained with Alloy qualification | Instrumentation remains; it does not restore product trace-file output. |
| 105 | `CefCommandLine::AppendSwitchWithValue("log-net-log", ...)` | Runtime-curtailed | Product NetLog recording is disabled whether set through the API, startup callback, or argv. |
| 106 | `CefApp::OnBeforeCommandLineProcessing` | Retained with Alloy qualification | Startup customization remains, including `alloy-data-dir`; switches cannot revive removed services or product recording. The callback sees Brave's and CEF's default switches and has the last word over them. Since Chromium 158, Chromium's own startup checks run after it, so `disable-web-security` needs a non-default `user-data-dir`, also when an app adds it here. |
| 107 | `CefSettings.javascript_flags` | Retained with Alloy qualification | Supported V8 flags remain; they do not widen network admission or override product diagnostics policy. |

## Browser creation, Views, popups, and policy UI

| # | Surveyed API or setting | Disposition | Alloy behavior or replacement |
|---|---|---|---|
| 108 | `CefBrowserHost::CreateBrowser` | Runtime-curtailed | Native windowed creation requires `CEF_RUNTIME_STYLE_ALLOY`. Rejected requests return `false`. OSR still forces Alloy style. |
| 109 | `CefBrowserHost::CreateBrowserSync` | Runtime-curtailed | Same style restriction; rejection returns null. Guest OSR continues to use synchronous creation. |
| 110 | `CefWindowInfo.runtime_style` | Runtime-curtailed | Select `CEF_RUNTIME_STYLE_ALLOY` for a windowed browser. Windowless creation uses Alloy style. |
| 111 | `CEF_RUNTIME_STYLE_CHROME` | Runtime-curtailed | Enum value retained; Chrome-hosted creation is rejected. |
| 112 | `CefBrowserView::CreateBrowserView` | Runtime-curtailed | Supply an Alloy-style delegate; default/Chrome-style creation returns null. |
| 113 | `CefBrowserViewDelegate::GetBrowserRuntimeStyle` | Runtime-curtailed | Override to return `CEF_RUNTIME_STYLE_ALLOY` for a new top-level browser view. |
| 114 | `CefWindow::CreateTopLevelWindow` | Runtime-curtailed | Supply an Alloy-style window delegate; default/Chrome-style creation returns null. |
| 115 | `CefWindowDelegate::GetWindowRuntimeStyle` | Runtime-curtailed | Override to return `CEF_RUNTIME_STYLE_ALLOY` for a supported Views window. |
| 116 | `CefBrowserView::GetChromeToolbar` | Removed | Build the toolbar with generic Views controls or embedder UI. |
| 117 | `CefBrowserViewDelegate::GetChromeToolbarType` | Removed | No Chrome toolbar selection. |
| 118 | `CefBrowserHost::CanExecuteChromeCommand` | Removed | No Chrome command dispatch; query the specific operation in your embedder. |
| 119 | `CefBrowserHost::ExecuteChromeCommand` | Removed | Call the specific retained API for the desired operation. |
| 120 | `CefCommandHandler::OnChromeCommand` | Removed | Dispatch commands from the embedder's own UI. |
| 121 | `CefCommandHandler::IsChromeAppMenuItemVisible` | Removed | Manage visibility in the embedder's own menu. |
| 122 | `CefCommandHandler::IsChromeAppMenuItemEnabled` | Removed | Manage enablement in the embedder's own menu. |
| 123 | `CefCommandHandler::IsChromePageActionIconVisible` | Removed | Manage page actions in the embedder's own UI. |
| 124 | `CefCommandHandler::IsChromeToolbarButtonVisible` | Removed | Manage buttons in the embedder's own toolbar. |
| 125 | `CefBrowserSettings.chrome_status_bubble` | Runtime-curtailed | Field retained for layout. No Chrome status bubble in supported styles. |
| 126 | `CefBrowserSettings.chrome_zoom_bubble` | Runtime-curtailed | Field retained for layout. Zoom itself remains available without Chrome's bubble. |
| 127 | `CefSettings.use_views_default_popup` | Runtime-curtailed | Field retained for layout; it cannot select a Chrome-created Views popup. |
| 128 | `CefLifeSpanHandler::OnBeforePopup` | Retained with Alloy qualification | Alloy-style popup handling remains; requesting an unsupported Chrome host cannot create it. |
| 129 | `CefLifeSpanHandler::OnBeforeDevToolsPopup` | Removed | No Chrome DevTools frontend popup; CDP transport and [guest DevTools](guest-devtools.md) remain. |
| 130 | `CefBrowserProcessHandler::GetDefaultClient` | Removed | Pass a client explicitly when creating a browser or view. |
| 131 | `CefBrowserProcessHandler::GetDefaultRequestContextHandler` | Removed | Supply a handler when explicitly creating the request context. |
| 132 | `CefSettings.chrome_policy_id` | Retained with Alloy qualification | Local platform policy remains separate from unsupported cloud management transport. |
| 133 | `CefDisplayHandler::OnContentsBoundsChange` | Retained with Alloy qualification | Handle bounds in the embedder or OSR integration; no Chrome Views default placement. |

## Page source

This row is not part of the 133 surveyed exceptions either.

| # | API | Disposition | Alloy behavior or replacement |
|---|---|---|---|
| 140 | `CefFrame::ViewSource`, `MENU_ID_VIEW_SOURCE` | Runtime-curtailed | The call does nothing and the default context menu has no such item. CEF wrote the page to a file in `/tmp` and opened it with another program. Use `CefFrame::GetSource` and show the text in the app. |

## Added in Chromium 158

These rows are not part of the 133 surveyed exceptions. They describe API that
CEF added after the survey.

| # | API | Disposition | Alloy behavior or replacement |
|---|---|---|---|
| 134 | `CefBrowserHost::SendMouseEvent` | Retained with Alloy qualification | Replaces the deprecated mouse calls. Counts as user activity for [auto-lock](profile-auto-lock.md), except a leave event. |
| 135 | `CefBrowserHost::SendWheelEvent` | Retained with Alloy qualification | Counts as user activity for auto-lock. |
| 136 | `CefBrowserHost::SendKeyboardEvent` | Retained with Alloy qualification | Counts as user activity for auto-lock. |
| 137 | `CefBrowserHost::SendGestureEvent` | Retained with Alloy qualification | Counts as user activity for auto-lock. |
| 138 | `CefInputHandler`, `CefClient::GetInputHandler` | Retained with Alloy qualification | Regular browsers only. [Guest views](guest-mode.md) are not `CefBrowser` objects and have none of the calls in this table; they keep their own input API. |
| 139 | `CefWindowDelegate::OnKeyboardEvent`, `CefTextfieldDelegate::OnKeyboardEvent` | Retained | Replace the deprecated `OnKeyEvent` forms in supported Views windows. |

## Added in Chromium 160

Brave turned the Window Management interface off for pages, because it shows which
screens are attached: `getScreenDetails()`, `screen.isExtended`, `screen.onchange` and
the `window-management` permission. So `CEF_PERMISSION_TYPE_WINDOW_MANAGEMENT` is not
asked for. An app that needs it starts with `--enable-features=BraveWindowManagement`.

Chromium removed the switch `--disable-gpu-compositing`. Alloy keeps it: without a
graphics card, drawing directly is several times faster than software that imitates one.

CEF added no calls, only values, for apps that build with
`CEF_API_VERSION` 16000 or experimental. Older API versions keep the old names.

| # | API | Disposition | Alloy behavior or replacement |
|---|---|---|---|
| 141 | `DOM_FORM_CONTROL_TYPE_RANGE_GROUP` | Retained | A new form control type for `CefDOMNode::GetFormControlElementType`. |
| 142 | `CEF_CONTENT_SETTING_TYPE_WEBAUTHN_AMBIENT_SIGNIN_DATA`, `CEF_CONTENT_SETTING_TYPE_PUBLIC_KEY_CREDENTIALS_REMOTE_CLIENT_DATA_JSON` | Retained | New content settings of Chromium. |
| 143 | `CEF_CPAIT_ON_DEVICE_AI` | Runtime-curtailed | An icon of Chrome-style windows, which Alloy does not offer. |
| 144 | `CEF_PERMISSION_TYPE_TOP_LEVEL_STORAGE_ACCESS` and the content settings `DEPRECATED_PPAPI_BROKER`, `DEPRECATED_ACCESSIBILITY_EVENTS`, `DEPRECATED_FEDERATED_IDENTITY_ACTIVE_SESSION`, `REDUCED_ACCEPT_LANGUAGE`, `TOP_LEVEL_STORAGE_ACCESS` | Renamed | The names end in `_DEPRECATED` now and keep their values. Chromium no longer uses them. |
