<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental profile auto-lock

Alloy enforces encrypted-profile locking. The embedder supplies policy through
`AlloyProfile::SetAutoLock(idle_milliseconds, handler)` on browser UI after
`CefInitialize`. Zero disables idle locking only; a negative duration is refused.
No Wakaba idle duration or persisted default is built into Alloy.

CEF initialization adopts profiles created/opened before initialization too.
`CefShutdown` joins profile locking even when the embedder retains the profile
or never created a request context. Closing an individual tab is not quitting
the browser. Abrupt process death relies on OS process teardown, not a callback.

## Triggers and availability

| # | Trigger | Mechanism |
|---|---|---|
| 1 | Browser close | CEF shutdown joins the profile lifecycle before its runners stop |
| 2 | Idle | Monotonic engine timer; trusted CEF key, mouse, touch and IME input resets it |
| 3 | Sleep | System-bus logind Manager `PrepareForSleep(true)`, including its initial property |
| 4 | Screen lock | Own logind Session `Lock` and `LockedHint`, plus session-bus ScreenSaver `ActiveChanged(true)` |
| 5 | User switch | Own logind Session `Active=false` or removal |

Triggers 3 to 5 lock by default. `SetSystemLockReasons(reasons)` chooses among
them: it adds up `1 << reason`, and zero ignores what the system reports. An app
whose user wants to go on after sleep leaves `ALLOY_LOCK_SLEEP` out. Sleep then
begins no lock, but still shortens one that is already running. Idle time,
`NotifyLockSignal`, `LockAsync` and closing the browser lock as before. The
choice is runtime policy of the app and is not stored in the profile.

Alloy looks for its own session and never takes the arbitrary currently active one:

1. `GetSessionByPID` of its process. Desktops start programs in units of their own,
   which belong to no session. Then
2. the session named by `XDG_SESSION_ID`, and then
3. the `Display` session of its own logind user,

the last two only if they are a login of the own user at the machine, so with a seat.
A login over the network has no screen to lock, and nobody leaves the machine when it
ends. Without a session, screen lock through logind and user switch are reported as
unavailable. Alloy subscribes before it reads the session's state.
The existing Linux ScreenSaver service names from Chromium's idle implementation
are supported. These mechanisms do not start a service or install a daemon.
Resume, unlock and becoming active never unlock a profile.

`OnLockTriggersChanged(mask)` reports availability: each reason's bit is
`1 << reason`. Engine idle and browser close are always available. Missing
Linux providers are not interpreted as user activity or an unlocked desktop.
The embedder chooses its unsupported-provider policy and may supply trusted
sleep/screen-lock/user-switch events with `NotifyLockSignal`. UI input outside
CEF surfaces can call `NotifyUserActivity`; DOM events/background work do not
reset the timer. The input timer measures activity delivered to this profile,
not activity in another application or an unavailable OS-wide idle oracle.

Windowless IME set-composition, commit-text, finish-composition and
cancel-composition count at native browser UI admission, immediately before
dispatch to a live platform delegate. Rejected non-windowless calls and calls
without a delegate do not count. This applies to ordinary encrypted-profile
windowless consumers as well as guest streaming.

## Lock completion and tab UI

Automatic, supplied and explicit runtime locks share the original profile's
key/native-cache teardown barrier. Navigation admission closes first, including
retained contexts and prepared configurations. A document whose commit was
sent before that still arrives, and its page ends with the others. Entry is safe inside observer and
embedder callbacks: native destruction runs in a posted task after the triggering
callback returns. Repeated UI lock calls join the transition and each accepted
callback receives its completed result. The generation's WebContents and
observers are destroyed while native services remain admitted. Native profiles
finish their teardown notifications, completed writes are flushed, and only then
are service admission, plaintext caches and keys closed. Pending unlocks are
cancelled, and completion waits for their transient keys.
Public context access goes through CEF's initialization check, which rejects the
same pending generation immediately. This refuses filter/preference writes,
embed-list changes and embedded-state configuration without closing native
services used during teardown. Profile setters and record deletion reject the
pending transition before obtaining their settings projection. Queued APIs may
return true for delivering a CANCELLED reply; that is not mutation admission.
`OnLocked(reason, result)` is a transient UI callback, not a stored event log.
Once the pages are gone, open site stores get time to save: at most two seconds before
sleep, otherwise as long as something is being written, until nothing has been written
for 30 seconds. The profile's settings are saved after that, and then the keys are wiped.
Alloy takes no logind delay inhibitor, so an embedder that needs the lock to
finish before sleep must hold one until `OnLocked`.
Only OK acknowledges completed teardown. Failed operations are not represented
as successful locks. The ordinary explicit `LockAsync` completion remains.

All original CEF browsers are retired. The handler may close its application's
UI tabs, or retain their UI shells and show its own locked page in a separate
stateless context. It cannot keep using the retired encrypted context or delay
key wiping. Unlock requires the selected key source again and a fresh context;
old contexts remain revoked. The handler may reenter or release its owners.
An embedder handler holding its profile should clear that reference or replace
the handler with NULL when releasing it, as with other reference-counted CEF
callbacks. CEF shutdown releases the handler after its final callback.

## Verification

On `alloy-do-build`, workspace `/home/builder/work/alloy-b`, with
`TMPDIR=/home/builder/work/alloy-b/tmp`:

```sh
python3 repo/tools/profile_probe.py --out src/out/Verify_Alloy --check autolock
python3 repo/tools/profile_probe.py --out src/out/Release_Alloy --check autolock
```

The public SDK consumer uses a private loopback network namespace and owned
D-Bus service doubles, not a real suspend or desktop lock. It exercises actual
production logind/screensaver subscriptions, native input idle reset, key/read
refusal, original page/worker process retirement, both tab UI choices, explicit
unlock/readback and browser-close locking of retained standalone profiles.
Explicit lock and browser close also run while a server holds a navigation:
the completed native preference is read back after unlocking or reopening,
and the retired context cannot admit another document or native preferences.
Callback-lock cases also attempt filter/preference replacements, both embed-list
setters and record deletion before the posted teardown. Refusals are checked
immediately or through their cancellation callbacks, and reopening verifies that
only the previously accepted filters, preference and site record persisted.
`alloy_site_records_unittests` also covers timer lifetime and D-Bus parsing,
initial state, provider absence/loss and session ownership. Physical desktop
locker integration and a real suspend are outside this fixture.

Independent `ime-set`, `ime-commit`, `ime-finish` and `ime-cancel` consumer cases
focus an editable before arming idle; finish/cancel also prepare a composition
before arming. Each dispatches only its selected native IME operation during the
idle interval, observes its dispatch receipt and editable outcome, survives the
original idle deadline, then observes idle lock and retirement after input ends.
Synthetic DOM keyboard events continue throughout and cannot prevent that lock.
The original native-key and explicit embedder-activity cases remain covered.
