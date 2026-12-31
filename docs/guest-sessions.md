<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental guest sessions

Linux guest sessions apply pre-engine Landlock write refusal and verified RAM
scratch, with Chromium's user-namespace sandbox. See `guest-protection-linux.md`
for the actual limits, including deliberate same-user inspection and metadata.
M3 adds the experimental CPU stream capability described in `guest-streaming.md`;
native integration and accessibility have separate capability reports. Required
protection that is unavailable refuses admission; it never selects an in-process
or weaker-session fallback. No user namespaces means no guest activation.

The app keeps control of policy. Existing `Cef*` APIs and in-process contexts
keep their behavior. Starting a session does not call `CefInitialize`, alter
the app environment, or apply restrictions to the app process.

## SDK and startup

Include `include/alloy/alloy_guest_session.h`. Define
`CEF_API_VERSION=CEF_EXPERIMENTAL` and use the generated C headers and C++
wrapper from the same output as `libcef`. New declarations use `Alloy*`;
CEF's translator generates the C API and counted-reference wrappers.
Before using a standalone session client, select and verify the native API hash
with `cef_api_hash(CEF_API_VERSION, 0)` and `CEF_API_HASH_PLATFORM`. Normal CEF
startup also does this, but is not required by the guest-session client.

Bundle `alloy_guest_host` (static Linux entry), `alloy_guest_engine`, `libcef`
and CEF resources together. The library resolves only its sibling bootstrap;
there is no caller-supplied executable, shell command, public CDP listener or
discoverable session socket. The translated `AlloyRunGuestHost` entry is for
the bundled engine, not app initialization.

Create immutable settings with `AlloyCreateGuestSettings`: explicit memory or
stateless mode, KEEP/CUT working network state, minimum protection, and optional
read-only list data. CUT is stateless-only. No encrypted-profile root or key is
accepted. Unsupported platforms return unavailable through null factories;
macOS/Windows backend parity is not claimed.

For Landlock data-write refusal, settings can be created as follows:

```cpp
auto settings = AlloyCreateGuestSettings("memory", "keep", "data-writes-denied",
                                          false, "");
auto session = AlloyStartGuestSession(settings, handler);
```

The handler's `OnPrepared(session, protection, capabilities)` inspects the
copied report and explicitly calls `session->Accept()` or `session->Close()`.
Only the `ACTIVE` state callback acknowledges acceptance. No requested URL
is loaded before acceptance. From ACTIVE, `CreateView(width, height, handler)`
queues a headless viewport; its `OnReady` callback supplies an `AlloyGuestView`
whose `Navigate` method uses CEF's URL/scheme admission. This is not a remote `CefBrowser`
facade. Multiple views use one context; different sessions use different
contexts and browser crash groups.

`Navigate` returns a nonzero, increasing request ID local to that view, or zero
if rejected. Invalid URLs are rejected before admission; they do not change the
live document or emit a completion. Native URL normalization is shared with CEF,
including bare-hostname scheme insertion.

A queued navigation belongs to its view, not a URL or stream generation. Each
accepted request gets exactly one `OnNavigationComplete(view, request, document,
status)`, including failure, cancellation by a newer request, or retirement on
close. A request cancelled before native start reports `ERR_ABORTED` (-3) and
document 0; it is not attributed to the current document. Native-initiated
loads retain their document reports with request 0. Title and frame events
remain keyed by document.
A navigation racing an external kill either loads or completes with
`ALLOY_GUEST_NAVIGATION_RENDERER_CRASHED` (-10000), distinguishable from native
app/user cancellation (`ERR_ABORTED`, -3). The constant is declared in
`include/internal/alloy_guest_navigation_types.h` for C and C++ consumers.
The app receives an actual outcome, not just the earlier queue acknowledgement.
There is no automatic retry: after a crash abort the next app-requested navigation
loads in a new renderer. A replacement document or closed view still retires
the original intent explicitly. No process-readiness check can serialize a
navigation with a kill sent outside the browser before that process exits.
Native document adoption is independent of that single-use outcome: a pending
cross-site renderer can still commit after the old primary crashes. Its matching
document, title and stream become live without a second completion callback.

`OnRendererGone(view, document)` reports that the page's renderer ended, also
while the page was idle and no request is there to complete. The view stays open;
`Reload` or `Navigate` loads in a new renderer. A request that was still loading
completes after this call. Closing a view does not cause it, and the crash of a
cross-site frame inside the page is not reported.

## When the advertisements of a page are hidden

`OnAdvertsHidden(view, document)` says that the first round of hiding is over in
`document`: the filter lists were asked about everything that the document had when it
was parsed, and what they name is hidden. The same goes for each frame that was parsed
by then. An app that reads the page itself from here on finds none of it.

The event comes once for each document whose parsing ends or is stopped, also when there
was nothing to hide, without lists, with ad blocking off, and for files and error pages.
It comes after the state with the document's address. It does not wait for the load,
which can end before or after it.

| # | Page | Event |
|---|---|---|
| 1 | A picture, a style sheet, an `async` script or a frame never arrives | Comes. The load does not end |
| 2 | The page never finishes arriving: a script without `async` that hangs, also a `defer` script or a module, a style sheet with a script after it, HTML without an end | None until `Stop()`. Then it comes for what is there |
| 3 | The page loops in a script while it is parsed | None. Only a new navigation or `Close()` helps |
| 4 | The page is left before its round is over | None for it. The next document gets its own |
| 5 | A request ends without a page, for example a download | Comes with the new document number for the page that stays |
| 6 | A page returns from the back-forward cache | Comes with the new document number |

There is no time limit, so **an app needs its own**, as for the load. In row 2 it calls
`Stop()` when that runs out.

What a page adds later is hidden soon after it was added, without a word. This includes
frames that are parsed after the page. In the standard mode a rule that turns out to
name the site's own content is taken back a moment later.

Pictures and accessibility updates travel by themselves, so one that was on its way can
arrive after the event and still have an advertisement:

- **Pictures:** wait for one with `HasAdvertsHidden()`. It was taken after the page had
  drawn itself without them. One comes as soon as the page has drawn, also when nothing
  in it changes. A page that hangs, waits for a style sheet or is not seen draws nothing,
  so none comes, though the event did.
- **Accessibility:** a tree of the page with `loaded: true` has none of them. Where the
  load may never end, call `Resync()` after the event. The snapshot that comes at once
  can be older. The next update with the tree of the page (`root_tree`) is its answer.
  If that snapshot has `coalesced_updates`, the answer may be in it already: call
  `Resync()` again.

## Navigation controls

`GoBack()`, `GoForward()` and `Reload(ignore_cache)` return IDs from the same
sequence as `Navigate`, with the same single completion. They return zero only
when the view is not ACTIVE. `Stop()` has no ID of its own.

| # | Case | Completion |
|---|---|---|
| 1 | Page loaded, or restored from the back-forward cache | HTTP status, or 0 when there is none (for example `data:`), new document |
| 2 | Same-document history entry (for example a hash) | 0, current document |
| 3 | Only subframes navigate | 0 at once, current document; the frames load afterwards |
| 4 | No entry to go to, or nothing to reload | `ERR_ABORTED`, document 0 |
| 5 | Reload of a page that was the result of a form POST | Where the form data is kept: `ERR_ABORTED`, document 0, and the page stays. A stateless session keeps none and sends a plain GET. The form is never sent again |
| 6 | `Stop()`, or the page calling `window.stop()`, before the load finished | `ERR_ABORTED` |
| 7 | A link straight to a video or sound file | As row 1: the HTTP status, once the player has its first data or waits for it in vain. The server is asked twice, for the page and for the player |
| 8 | A download, also of a video or sound file | `ERR_ABORTED`, and the page before it stays |

Commands apply to what the view shows when they arrive, so each one counts:
two quick `GoBack()` calls go back two entries, and the first may complete with
`ERR_ABORTED`. A `Navigate` still replaces an unstarted `Navigate`.

An error page stays until the app loads something. Unlike Chrome, a guest does
not load a failed address again by itself.

Chromium's history rules apply. `GoBack()` and `GoForward()` skip entries that a
page added by itself until the user has interacted with the page. If Chromium
drops a cached page while restoring it, the request completes with `ERR_ABORTED`
and the page then loads normally, reported with request 0.

`OnNavigationStateChanged(view, url, can_go_back, can_go_forward, is_loading)`
supplies what an address bar and its buttons need. The first call follows
`OnReady`; later calls report changes. Quick intermediate states may be skipped,
but the latest state always arrives, after the events that caused it. `url` is
the last committed URL and may be empty.

To learn that you have heard every state up to a moment, call the view's
`GetEffectiveProtection` then, with any `http` or `https` address. Its answer comes in
line with the states: those from before the guest answered arrive first, and none of
them arrives later. False from the call means that no answer comes. A null answer says
nothing about the states: the address was refused, or the view or session ended.

## Untrusted certificates

A guest refuses every certificate it does not trust, in every view, frame,
worker and WebSocket, unless the app decides otherwise with
`SetCertificateHandler`. See [untrusted certificates](guest-certificates.md).

A refused navigation completes with the certificate error, for example
`ERR_CERT_AUTHORITY_INVALID` (-202), and the view shows Chromium's plain error
page. A refused resource fails like any network error.

## Sequences, ownership and shutdown

| # | Contract | Behavior |
|---|---|---|
| 1 | Lifecycle | STARTING, PREPARED, ACTIVE, CLOSING, CLOSED; failures are explicit |
| 2 | Callbacks | One dedicated serialized client sequence per session, independent of app-side CEF UI |
| 3 | Queued methods | True (or a nonzero navigation request ID) means queued, not completed; callbacks observe actual results |
| 4 | Reentrancy | Callbacks may close/release owners; closing synchronously stops new client admission |
| 5 | Identity | Session, view, native document, request and stream generation remain distinct; IDs are not authority |
| 6 | Close | Graceful: cancel view owners, run native browser close (page handlers may delay), then wait for supervisor teardown/reaping |
| 7 | Failure | Browser death ends the session; renderer/GPU recovery uses fresh generations under unchanged protection |
| 8 | Final callback | View cancellation/retirement precedes session OnClosed; no callback resurrects a retired owner |
| 9 | Terminate | Forced and idempotent in any state, including pending Close; skip page handlers, reap owned children, and deliver the same single final completion; no-op after CLOSED |

Alloy selects no close timeout. An app that wants timed escalation calls
`Terminate()` itself. Termination disconnects supervision from the calling thread,
so a stalled native page or control consumer cannot prevent process teardown.

Retain objects needed beyond a callback. In native C, each refptr callback
argument transfers one counted reference; release it, including session,
protection, capabilities and view arguments. Release returned settings/session
references and free userfree strings with `cef_string_userfree_free`.
Avoid app-created handler/session cycles; release app references on completion.

Titles and completion values are live copied events. Alloy adds no request,
blocked-attempt or interaction history. Test consumers retain only synthetic
observations under their explicit evidence directories.

## A guest at rest

A session that nobody uses sleeps. Its browser process has no turn of its own: the
host waits inside Chromium's message pump, and three things can wake it.

| # | What | How it wakes the host |
|---:|---|---|
| 1 | Native work: a page that changes, a load, a timer of Chromium, a child that ended | It is a task or a handle of the pump that the host sleeps in |
| 2 | The app: a message, or the end of the connection | The control socket is one of the handles that the pump watches |
| 3 | A time that a step of the host waits for: the retry of GPU pictures, the end of the wait for the first GPU picture at startup | An alarm (`HostAlarm`) or timer, which is a task |

The host's own steps are not told what changed. It therefore sleeps only after a whole
turn in which nothing happened: no task ran, no step did anything, no message came or
went. A step that waits for a time must set an alarm; there is no periodic look that
would hide a forgotten one. While output waits for a slow app, no native work runs, and
the host sleeps until the app reads or is gone.

Pages, workers and Chromium's services have timers of their own, which still run.
The supervisor and the init of the enclosure look for ended children 10 times a second.

Alloy's threads in the app's process have names that begin with `Alloy`, for tools:
`AlloySession`, `AlloySupervisor`, `AlloyStream`, `AlloyMedia`, `AlloyIntegrate`,
`AlloyAccess`, `AlloyAccessRead`, `AlloyDevTools`, `AlloyGpuFences` and
`AlloyCapture`.

## Process and extension boundary

The app uses a C-only
`clone3(CLONE_PIDFD|CLONE_NEWUSER|CLONE_NEWPID|CLONE_NEWNS)` adapter,
not a shell, a spawn-then-pin sequence or post-fork C++. The top static entry is
PID 1 in the guest enclosure. Its original pidfd exists atomically with the
process; its death makes Linux kill and reap every enclosure member, including
stopped processes and native forks that have not registered yet. The app's
signal mask, dispositions, child reaper and namespace membership stay unchanged.

Before its fixed exec, the enclosure child makes mount propagation private,
mounts procfs for its PID namespace and starts its own POSIX session. Real CEF
needs matching `/proc/<pid>` lookups for native renderer status; the inherited
outer procfs resolves those local numbers to unrelated processes. This does not
add a read-only filesystem view or IPC isolation, or expand proc write grants.

The enclosure also mounts its own 1 GiB tmpfs at its private `/dev/shm`, with
noexec, nosuid and nodev. HOME, XDG, CEF and temporary writer paths use that
mount; no `alloy-guest-*` directory is created in shared RAM or on disk. The
kernel reclaims the mount after the last reference ends, including app/init or
supervisor SIGKILL. Cleanup does not depend on a supervisor walking directories.
This is not a same-user tenant boundary: a program deliberately inspecting
`/proc/<pid>/root` can read scratch and hold a reference that retains its memory
after the guest ends. The report discloses this observer limit; no dumpable or
extra isolation mechanism is selected.

The static init owns a real SIGKILL/waitid probe and a gated supervisor. READY
and the app's Close/Terminate share one locked admission decision. One dedicated
app-side custody thread performs capability checks, signals and final waits.
Close/Terminate post requests; the calling thread's later seccomp or signal
policy does not supply teardown authority. The custody thread remains responsive
while the callback worker is blocked, including when init or its supervisor is
stopped. Failed force attempts remain pending and retry. A refused final wait
retains the exact pidfd and retries without publishing completion or dropping
the reaping obligation. Failures remain recorded even after eventual cleanup.
Final completion waits for the original init's exit barrier, not control EOF or
the FINISHED receipt alone. App forks close inherited session handles without
shutting down the parent's endpoints. No product close timeout is selected.

Alloy's static children use the same clone3 pinned creation primitive. Native
Chromium namespace/zygote forks remain inside the kernel enclosure. The fixed
static entry closes ungranted inherited
handles and stdio, sanitizes loader/plugin/desktop environment, registers the
runtime with the supervisor, and seals actual pre-engine facts before the fixed
engine exec. The Linux lock adds actual write refusal and managed RAM paths;
bootstrap startup facts alone are not the enforcement proof.

The supervisor obtains kernel sender credentials, pins the process, then proves
the private registration peer is still live before acknowledging
each entry. Native exec and zygote-fork routes preserve registration capability
and obtain fresh liveness endpoints. Peer endpoints do not leak into descendants.
Threadless Linux liveness notification preserves Chromium's single-threaded
sandbox setup; parent-death signals are supplementary, not the cleanup authority.
Close and runtime admission share one supervisor sequence.

Before admission, refused clone3 flags, user-namespace ID mapping,
`pidfd_send_signal(SIGKILL)` or `waitid(P_PIDFD)` produce an unavailable report
naming the operation and errno. Resource exhaustion or a corrupt/failed launch
is a failure, not a successful cleanup or a weaker retry. No clone fallback or
newer `SO_PEERPIDFD` baseline is used. Flatpak, strict Snap and default Docker
seccomp do not currently support this route when their policies deny those
operations. Flatpak's parked adapter is not enabled by an environment marker.

The control envelope negotiates protocol, build, experimental API hash and
feature availability. It uses explicit byte order, exact lengths and ordered
sequence numbers, not native C++ layout. Logical control messages are chunked
independently of socket packet size and accommodate Chromium's URL limit.
The host yields its native producer batch when control output is queued and
admits another batch or command only after that output drains. Title state
coalesces per original owner; reliable control remains ordered. A stalled
consumer neither grows an unbounded event queue nor triggers a quota failure.
Unexpected control handles are closed and rejected. The inherited resource lane
belongs to the same session; later resource transport does not replace control.

Separate GN/provider owners exist for `linux_lock`, `stream`, `media`,
`integration`, `accessibility`, `namespace_lock` and `capture`. Empty providers
return unavailable. Injected provider completions return to the owner sequence,
validate original ownership, and complete once or are explicitly cancelled.
No default provider calls desktop services. These extension slots do not claim
that M1 already contains arbitrary OS IPC/device effects or implements native
clipboard, audio, file, capture or accessibility adapters.

The normal Chromium sandbox remains enabled. There is no `--no-sandbox`
fallback. Display-server-free headless Ozone is used by the foundation consumers;
CPU startup is not GPU transport or 1080p60 evidence. Scratch, swap, external
services, metadata and persistence limits remain in the copied protection report.

## Verification

Lifetime custody verification uses cloudbuild task `gm-lifetime`, guest
`alloy-gm-lifetime`, workspace `/home/builder/work/alloy`, with
`TMPDIR=/home/builder/work/tmp`. On that guest, after the matching build:

```sh
python3 repo/tools/guest_lifetime_probe.py --evidence evidence/lifetime-fixtures-new
python3 repo/tools/guest_lifetime_sdk_probe.py --out src/out/Verify_Alloy --evidence evidence/lifetime-sdk-new
python3 repo/tools/testdata/guest-lifetime/zygote_probe.py --out src/out/Verify_Alloy --evidence evidence/lifetime-zygote-new
python3 repo/tools/guest_scratch_probe.py --out src/out/Verify_Alloy --evidence evidence/lifetime-scratch-new
python3 repo/tools/guest_lock_probe.py --expected-hostname alloy-gm-lifetime --out src/out/Verify_Alloy --check all --evidence evidence/lifetime-lock-new
```

The lifetime matrices exercise default SIGCHLD, SIG_IGN, SA_NOCLDWAIT and an
app-owned reaper. Fixture-only PID reuse, seccomp filters and interposition do
not change the product launch path. The receive/fork test holds a newly received
pidfd before publication and verifies the app's fork closes it. The root-only
zygote tracer holds an actual Chromium newborn before registration, detaches it
in confirmed SIGSTOP, and retains its original pidfd across custodian loss.
Each invocation needs a new evidence path; repeat the SDK, zygote and existing
gates against Release as well.
The scratch matrix verifies ordinary mount invisibility and no remaining mount,
open-file or mapped-file reference after death, except its explicit same-user
observer cases. Those verify retention until the observer closes its handle or
unmaps the file, including a mapping whose descriptor was already closed.

The M1 execution plan names DigitalOcean `alloy-gm-m1`, task `gm-m1`, allocated
in sfo2 under addendum 01. All commands run there, from
`/home/builder/work/alloy`, with `TMPDIR=/home/builder/work/tmp`:

```sh
python3 repo/tools/alloy_build.py --config verify --target cefclient --target alloy_guest_host --target alloy_guest_session_unittests
src/out/Verify_Alloy/alloy_guest_session_unittests --test-launcher-retry-limit=0
python3 -m unittest discover -s repo/tools/tests -p test_guest_session_probe.py -v
python3 repo/tools/guest_session_probe.py --out src/out/Verify_Alloy --check foundation --evidence evidence/guest-mode/m1/foundation-01
python3 repo/tools/guest_session_probe.py --out src/out/Verify_Alloy --check smoke --evidence evidence/guest-mode/m1/smoke-01
python3 repo/tools/guest_session_probe.py --out src/out/Verify_Alloy --check blocking --alloy-data-dir repo/tools/testdata/alloy-data --evidence evidence/guest-mode/m1/blocking-01
```

Use new evidence paths on each attempt. The checks require their respective
`GUEST_FOUNDATION_PASS`, `GUEST_SMOKE_PASS` and `GUEST_BLOCKING_PASS` markers and
complete result files, not a running process. The PR repeats the complete checks
against Release. The blocking fixture reuses committed rules/query data, observes
actual guest page outcomes, and uses a locally served unblocked counterpart so
network failure cannot masquerade as tracker blocking. It uses the original
HTTPS tracker URLs on loopback port 443 and a generated certificate trusted only
in the fixture's private NSS input. A short guest-sudo helper binds that port
and transfers the socket to the unprivileged test server; no root browser or
network configuration change is involved. It restores its exact
temporary guest `/etc/hosts` fixture block and never invokes legacy `/tmp`-writing
display helpers or changes legacy verification gates.
