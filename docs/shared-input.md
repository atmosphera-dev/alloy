<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Shared Linux OSR input

Use `<include/alloy/alloy_input.h>` with the matching experimental Alloy SDK
and API hash check. Create one `AlloyInputSeat` per native seat. Feed its
serialized app callbacks with the typed `AlloyInput*` factories. Feed keymap,
modifier and repeat-info updates without a view target. Wake the same sequence
at `GetRepeatDeadlineUs()` and feed `AlloyInputRepeatTick()` with the app's
current monotonic time. Guest-only embedders need no `CefInitialize()`.

The app owns hit testing and changes desktop coordinates into the DIP of the
surface actually presented. Create a target for each presented epoch, not for
each paint. For a guest use the stream and a frame presented from that stream;
the target copies its identity, not its frame lease. For regular OSR, create a
target on CEF UI using the host and the presented surface rectangle in view
DIP. Retire on the lifecycle owner before replacing the regular target on
navigation, resize, popup change or close. Retire the app-side guest target when
the guest reports new geometry/document ownership or closes. Never reuse a
retired target, and keep captured coordinates in the original target until the
last button is released or capture is lost.

The `Feed` result reports local admission, not DOM delivery. Guest IDs can be
correlated with `OnInteraction`, whose dispatch receipt is not page delivery
either. Regular dispatch is ordered on CEF UI and checks retirement again.
The corresponding low-level CEF and guest APIs remain available; do not also
send the same seat event through those APIs. Touch, IME, shell shortcuts and OS
clipboard are outside the shared seat.

The interactive guest reference app connects the existing M5 clipboard provider
to the focused Wayland seat's ordinary copy/paste selection. The compositor
handles ownership and transfers; only copied bytes cross the M5 connector.
There is no guest clipboard fallback or grant for script clipboard access. The
reference app follows Chromium on Linux: an explicit copy can publish despite
the no-history and no-cloud flags, but concealed copies are refused. System
clipboard managers may retain history outside Alloy's control. M5 continues to
pass the original flags to apps so they can enforce stricter policies. The
regular OSR parity lane uses Chromium's native X11 clipboard on a private
display; Wayland still provides the same keyboard and pointer sequence.
