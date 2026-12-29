<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental Guard API

Include `include/alloy/alloy_guard.h` in C++, or
`include/capi/alloy/alloy_guard_capi.h` in C. Use the matching experimental
SDK and library as described in [Experimental SDK API](experimental-api.md).

## #4: Traffic metadata

`alloy_traffic_class_t` describes page loads, page downloads, service workers,
WebSocket, WebTransport, WebRTC, on-behalf-of-page work, browser services and
unannotated traffic. `UNKNOWN` is the fallback for an unrecognized class.
`alloy_block_reason_t` describes whether the Guard denied the baseline
class, a traffic toggle was off, parental policy denied the operation,
unannotated traffic was denied, a bypass was closed, or another Guard reason
applied. There are no annotation hashes or verification-only class markers.

## #2: Traffic settings

The four preferences control favicons, OpenSearch, DNS prefetch and preconnect.
Each `AlloyTrafficSettingState` copies the native effective preference value,
managed status and user-modifiable status. A preference can be enabled while
other native conditions still suppress the operation.

Regular browser UI code uses `AlloyGetTrafficSetting`, `AlloySetTrafficSetting`
and `AlloyObserveTrafficSettings` with an initialized `CefRequestContext`.
The observer reports changes in value or provenance. Read initial values with
the getter. Pass NULL to clear the observer. Set returns false for managed,
nonmodifiable or unavailable preferences.

An ACTIVE `AlloyGuestSession` uses `GetTrafficSettings` and `SetTrafficSetting`.
True means the request was queued. The serialized client callback reports the
guest-native snapshot or the update result. Guest methods never use app-side
CEF preferences; guest updates last for the current session and never write
to disk.

## #1: Transient block events

Use `AlloySetBlockEventObserver` on regular browser UI, or
`SetBlockEventObserver` on an ACTIVE guest session. Events run on regular UI
or the guest's serialized client sequence. Each contains the class, reason,
URL or host, entry point and original view/document IDs when known. Zero IDs
mean unavailable. This is a Guard event, separate from Brave Shields events.

Axiom 1: product builds keep no request or blocked-attempt history and write
no request or Guard log. The observer receives events only as they occur;
there is no history, replay or disk storage. Any copy kept after delivery
belongs to the embedder.

Network admission never waits for the observer. A subscription admits up to
64 notifications, including one in flight through the callback and any
guest IPC. While full, it drops the newest event and counts it.
`GetDroppedBefore()` reports the accumulated count with the next delivery
and resets it. The count saturates at the maximum `uint32_t` value.
Replacing or clearing the observer discards pending notifications and resets
the count. An already running callback may finish.

## #8: Deny-only parental policy

Create an `AlloyParentalPolicy` with `AlloyCreateParentalPolicy`. Bit N denies
traffic class N; `UNKNOWN` and undefined bits are invalid. Use bare hosts
or registrable domains, without schemes, paths or ports. A registrable domain
also covers its subdomains. Invalid updates preserve the current policy.
An empty policy or NULL clears the additional denials.

Use `AlloySetParentalPolicy` on regular browser UI for an initialized
`CefRequestContext`. The native profile owns the policy for all current and
future storage partitions and network generations; contexts sharing that
profile share its policy and observers. `AlloyGuestSession::SetParentalPolicy`
queues the same deny-only rules in the guest and reports acceptance on the
client sequence. Rules are in-memory for the lifetime of the original profile
or guest session. A rule can only deny traffic the baseline would admit; the
Guard consults it without calling the embedder on network admission.

A site whose [record is damaged](site-records.md#a-damaged-record) is denied in the
same way and with the same reason until the record is deleted. That is not part of
the app's policy: changing or clearing the policy does not admit the site.
