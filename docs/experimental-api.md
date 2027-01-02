<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental SDK API

Alloy's declarations live in `src/cef/include/alloy/` and ship in the SDK under
`include/alloy/`. CEF's translator generates `include/capi/alloy/*_capi.h` and
the C/C++ wrappers from these declarations. These interfaces are experimental;
use bindings from the selected Alloy build rather than hand-writing them.

See [Building a browser](building-a-browser.md) for the integration sequence
and multi-account designs.

| # | Header | Surface |
|---|---|---|
| 1 | `alloy_profile.h` | Encrypted profiles, keys, site records and locking |
| 2 | `alloy_request_context.h` | In-process storage modes and capabilities |
| 3 | `alloy_guest_session.h` | Guest settings, sessions and views |
| 4 | `alloy_guest_protection.h` | Achieved guest protection and disclosed limits |
| 5 | `alloy_guest_stream.h` | Pictures, remote input and live interaction receipts |
| 6 | `alloy_guest_media.h` | Guest PCM and clock mapping (uses `AlloyGpuBuffer` from `alloy_gpu.h`) |
| 7 | `alloy_gpu.h` | Shared `AlloyGpuBuffer` lease and regular OSR GPU frame binding |
| 8 | `alloy_guest_integration.h` | App providers for native UI, clipboard and files |
| 9 | `alloy_guest_accessibility.h` | Guest semantic updates and native actions |
| 10 | `alloy_guest_devtools.h` | Private DevTools Protocol channel to a guest view |
| 11 | `alloy_guest_certificates.h` | App decisions about untrusted certificates in guests |
| 12 | `alloy_capture.h` | App-supplied capture for regular and guest views |
| 13 | `alloy_input.h` | Shared Linux input seat for regular OSR and guest streams |
| 14 | `alloy_guest_namespace_lock.h` | Namespace/package extension placeholder; the deferred M7 backend is unavailable |
| 15 | `alloy_guard.h` | Traffic classes, traffic settings, transient block events and deny-only parental policy |
| 16 | `alloy_status.h` | Bundled-data readiness, engine capabilities and effective protection |
| 17 | `alloy_app_network.h` | Purpose-declared regular-profile app requests and downloads |
| 18 | `alloy_clipboard.h` | [Clipboard of the desktop](app-clipboard.md) for regular views without a window system |
| 19 | `alloy_view.h` | [A page size that belongs to one view](zoom-settings.md#a-page-size-that-belongs-to-one-view) |

Define `CEF_API_VERSION=CEF_EXPERIMENTAL` for an SDK consumer. Before using
the API, call `cef_api_hash(CEF_API_VERSION, 0)` and compare the non-null result
with `CEF_API_HASH_PLATFORM`. Build with the headers and wrapper from that same
Alloy output; never substitute a stock CEF SDK.

The existing public `Cef*` surface is the in-process compatibility boundary:
use CEF lifecycle and browser APIs for supported OSR and Alloy-style windows.
Chrome-style windows and `chrome://settings` are outside Alloy's supported
surface. Use `Alloy*` for Alloy-specific storage policy and guest sessions,
and use the shared [capture provider](capture.md) in place of CEF media
permission hooks for microphone, camera and display inputs. A guest view is
not a remote `CefBrowser`, and Chromium or Brave internals are not SDK APIs.

| # | Topic | Entry points and contract |
|---|---|---|
| 1 | [Modes](profile-modes.md) | Stateless, memory-only and explicit encrypted request contexts |
| 2 | [Key sources](profile-key-sources.md) | Password, Linux Secret Service or an explicit embedder provider |
| 3 | [Profiles](encrypted-profiles.md) | Create/open, unlock, change the password, state and completed lock |
| 4 | [Site records](site-records.md) | Copied domain/last-visit snapshots and key-first deletion |
| 5 | [Decay](profile-decay.md) | Persistent `SetDecaySettings` / `GetDecaySettings` period/timebase policy |
| 6 | [Auto-lock](profile-auto-lock.md) | Runtime idle policy, native trigger availability and lock events |
| 7 | [Embedded exceptions](embed-list-settings.md) | Explicit directional lists, owned by the outer site's record |
| 8 | [Guest mode](guest-mode.md) | Separate browser sessions, explicit report acceptance and asynchronous closure |
| 9 | [Linux OSR input](shared-input.md) | One app-side XKB and pointer seat for regular OSR and remote guest streams |
| 10 | [Capture](capture.md) | App-supplied microphone, camera and display capture for regular and guest views; replaces CEF's media permission hooks |
| 11 | [Guard API](guard-api.md) | Typed traffic controls, live denial notifications and profile/session policy |
| 12 | [Status API](status-api.md) | Regular and guest readiness, capability discovery and protection snapshots |
| 13 | [App networking](app-network.md) | Cancellable app requests and native app downloads in regular profiles |
| 14 | [Regular-view GPU frames](regular-gpu-frames.md) | Shared retainable `AlloyGpuBuffer` leases and regular OSR GPU/CPU frame delivery |
| 15 | [Guest DevTools](guest-devtools.md) | Allowlisted CDP commands and live events for one guest view, without a listener |
| 16 | [Untrusted certificates](guest-certificates.md) | The app accepts or refuses certificates that a guest does not trust, by name, address and fingerprint |

## In-process profile threads and completion

Create/open/unlock, `ChangePassword` and synchronous `Lock` perform blocking crypto/filesystem
work on an embedder background thread; they can run before `CefInitialize`.
After a profile has native owners, `Lock` waits for UI teardown, so the embedder
must keep browser UI pumping. Use `LockAsync` on browser UI instead.

Record listing/deletion, embed lists, encrypted-context creation and auto-lock
configuration run on browser UI after `CefInitialize`. A queued method returning
true is not a successful result. Its callback reports completion asynchronously
on UI. False means unqueued and no callback. Only `ALLOY_SETTINGS_OK` is success;
`CANCELLED` is a lost/locked generation, not an empty successful read. Other
results distinguish invalid input, conflict, integrity and I/O failure.

Decay get/set run on a background thread with the other blocking profile calls.
Idle policy is separate: `SetAutoLock(milliseconds, handler)` runs on UI and is
runtime-only. Zero disables the respective decay/idle timer, not other lock
triggers. Alloy supplies no one-week or idle-time browser-policy default.

Callbacks can reenter and release owners. They retain the original profile
generation, never switch to a newly unlocked profile or a global context.
Unlocking requires a fresh encrypted context; old contexts stay revoked.

## In-process profile ownership

C++ uses normal `CefRefPtr` ownership. Native C passes one counted reference
for each refptr argument, including callbacks, and releases returned references.
Each record reference delivered in a C callback's array is transferred to the
caller; the array itself is borrowed. Copy or retain the records you need and
release each reference. Free userfree string results with
`cef_string_userfree_free`. Input strings and collection buffers remain owned
by the caller and can be released after a queued call copies them.

Returned domains and UI copies are plaintext owned by the embedder. Retaining
a snapshot does not retain a key or live record access. Clear displays and
copies when appropriate on lock/deletion; Alloy cannot erase application-owned
copies. Avoid profile/handler reference cycles, or break them when releasing UI.

## SDK verification

The normal build runs CEF's generation and updates the experimental hash.
After changing a declaration, run CEF's `tools/translator.py` with `--root-dir`
pointing to the prepared CEF tree, then run `tools/version_manager.py -c
--fast-check` from that tree to check its hash. Generated bindings and build
headers live in the prepared checkout/output; the Alloy repository tracks
declarations and translator patches.

From `/home/builder/work/alloy` inside the assigned `alloy-gm-m9` build VM,
with `TMPDIR=/home/builder/work/tmp` and `PYTHONDONTWRITEBYTECODE=1`, run
against the prepared Verify build:

```sh
python3 repo/tools/guest_acceptance.py --out src/out/Verify_Alloy \
  --check sdk-examples --evidence evidence/verify-sdk-examples
```

The check stages translated CEF headers and the selected build's `gen/cef`
headers in an isolated SDK include tree. Both examples must compile, link and
run with public SDK dependencies only. Each calls `cef_api_hash(999999, 0)`
and compares it with its own generated `CEF_API_HASH_PLATFORM`. Acceptance
also checks the pinned Linux hash
`537c2426f8d1a34613a1249df46c940d4248c94e`; update that pin for an intentional
experimental ABI change. Require `SDK_EXAMPLES_PASS`. Repeat with
`src/out/Release_Alloy` and a fresh evidence directory. The full
`--check cpu` run includes this SDK gate.
