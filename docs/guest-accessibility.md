<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental guest accessibility

After ACTIVE and view OnReady, obtain `view->GetAccessibility()` and call
`Start(handler)`. Availability is a separate `accessibility` capability, not a
filesystem-protection claim. No app-side CefInitialize or UI toolkit is needed.
The guest enables CEF's off-screen TreeOnly mode; it does not expose native
accessible windows or connect to a screen reader's desktop bus.

The app provides AT-SPI, UIA or NSAccessibility objects. Alloy provides native
tree data and native actions, not an OS integration service. The Linux reference
under `tools/guest_test_support/accessibility/` is an app-side test consumer;
neither it nor its dependencies are linked into Alloy.

## Ordered data and recovery

OnUpdate runs on a dedicated serialized AX client sequence. Dictionaries are
independent copies. A snapshot replaces the app's entire view forest. A delta
replaces the listed frame subtrees and removes the listed retired tree IDs.
Replacement subtrees avoid making apps implement Chromium's internal mutation
algorithm. A delta lists a frame's tree when its content changed, and the trees of
the frames inside a frame that moved, because their bounds changed with it. All
other trees stay as they are: **keep what a delta does not name.** When bounds
become available or unavailable, it lists every tree. A snapshot comes after
`Start` and `Resync()`, for a new document or geometry, and when updates coalesced.
An app can ask for the changed elements only, see "Only what changed".

| # | Update field | Meaning |
|---|---|---|
| 1 | `sequence`, `document`, `geometry`, `capture_us` | Decimal uint64 strings, without floating-point precision loss. Capture time uses the shared session clock. |
| 2 | `snapshot`, `scale` | Complete-forest replacement flag and M3's native device scale. |
| 3 | `trees`, `removed` | Replacement frame-tree dictionaries and retired tree-ID strings. |
| 4 | `events` | Native semantic/focus events: tree, node, kind and native action-request ID. Events are live, not retained history. |
| 5 | `root_tree` | The primary native frame's AX tree ID. Only that tree's focused-frame selection owns global focus; other frames can retain an old local focus. |
| 6 | `view_focused` | Actual native accessibility-view focus. A remembered local DOM focus is not an active platform focus while the view is blurred. |

Each tree contains `id`, decimal-string `generation`, `parent`, `focused_tree`,
`root`, `focus`, `loaded`, native selection object IDs/UTF-16 offsets and
`nodes`. Each node contains its numeric `id`, decimal-string incarnation
`generation`, `role`, `name`, `value`, `description`, `ignored`, `states`,
`actions`, `children`, `child_tree`, `attributes`, `bounds_available` and
`bounds` (`[x,y,width,height]`). Role/state/action and attribute names retain
Chromium's portable semantic enum names, not toolkit objects or C++ layouts.
Node IDs retain their signed 32-bit representation: generated renderer nodes
use negative IDs on this pin. Zero alone denotes an invalid node.

The client validates counters, values, finite rectangles, ownership and tree
relationships before delivery. Semantic updates larger than one control
envelope travel in checked parts on the existing ordered extension route and
are delivered atomically. A missing part or sequence gap invalidates the cached
model and requests a complete snapshot; deltas cannot leave it permanently
stale.
An update from a page that does not fit the tree held in the guest is refused, and
the guest asks for the whole tree again. It never ends the session. Every frame
answers such a request, also when the next one comes before its answer arrived, and
also while its page is still loading or after `Stop()` ended the load.

`Resync()` brings two things. At once comes a snapshot of what the guest holds, also
when the page hangs or its process is gone. It also asks every frame what it shows now,
and each answer comes as a delta with the whole tree of that frame, also when nothing
has changed (an app that takes partial trees gets the difference, which can be empty). A frame that hangs answers when it goes on, and its tree stays as it was
until then. A frame whose process is gone has no tree and does not answer. Elements that
are still there keep their identity; only the lines of a text (`inlineTextBox`) are new.
Calls do not add up: the page is asked at most once in 350 ms, and a frame that has not
answered yet only once more, after its answer. The last call always counts.

One update is on its way at a time. The guest sends the next one when Alloy in the app's
process has the last one, with everything that changed until then: so a large page is not
written more often than it can be read. Events of the same kind for the same element are
joined, and those of elements that are gone are left out. A new document, new geometry and
`Resync()` do not wait. Neither does the guest wait for a slow handler, see below.

Between the guest and Alloy in the app's process a tree in a delta has its changed elements
only, for every app. The guest computes all bounds. It compares each element with what it
sent last, bounds included, so it does not matter what changed it. It does so by 64 bits for
the bounds and 64 for the rest: a change that gives the same bits by chance, one in 2^64, is
not sent before the element changes again or a snapshot comes, which compares nothing.

A slow AX handler does not build an unbounded history queue. Pending updates
coalesce into one complete current snapshot with decimal-string
`coalesced_updates` describing skipped pending updates. Intermediate semantic
events may be omitted during coalescing; the latest native tree/focus remains
complete. This follows the foundation's current-title projection pattern.
M3's separate actual-interaction receipts are not coalesced or dropped here.

Tree and node incarnations are independent of geometry and document IDs.
Deleting a node retires its incarnation even if Chromium reuses its numeric
ID. Navigation, frame retirement, renderer recovery and closure retire the
original owners before new actions can be admitted. Reentrant handlers may
close/release endpoints; closing never authorizes a callback to resurrect one.

## Only what changed

A changed number in a page of 20,000 elements gives the app all of them. An app that keeps a
copy of each tree can do with the difference. Its handler returns true from
`AcceptsPartialTrees()`, which is asked once, during `Start`. For all other apps everything
is as described above.

In a delta a tree can then have `partial: true` and three lists. `nodes` has the new and the
changed elements, each with all its fields. `removed_nodes` has the IDs of those that are
gone. `moved` has those of which only the bounds changed, five numbers each:
`[id, x, y, width, height, id, x, ...]`. The app takes an update in this order:

1. If `snapshot` is true, forget all trees.
2. Drop each tree in `removed`.
3. For each tree in `trees` **without** `partial`: put it in the place of the copy with its
   `id`, or add it. All of the old copy is gone, also when its `generation` is the same.
4. For each tree **with** `partial`, in the copy with its `id`:
   1. drop each element in `removed_nodes`, but not what is in it: that has its own entry, or
      is somewhere else now;
   2. put each element in `nodes` in the place of the one with its `id`, or add it. If its
      `generation` is another one, it is another element that got the number;
   3. give each element in `moved` its new bounds;
   4. take over every other field of the tree, like `root`, `focus`, `loaded` and the selection.
5. Look at `children`, `child_tree` and `focus` only now. In between they can name elements and
   trees that are still to come, and the lists have no order to rely on.
6. Take `events`, `root_tree` and `view_focused`.

A tree is named also when nothing in it changed, for example as the answer to `Resync()`.
All three lists are empty then. The first update of a tree is never partial, nor is one with
which its bounds become available or unavailable, nor any tree in a snapshot.

While the handler is slow, waiting updates become one: a delta from what the app got last to
what is there now, with `coalesced_updates`. An element that came and went meanwhile is not in
it. If a snapshot is among them, it is a snapshot. After a gap Alloy asks the guest for a
snapshot by itself, and the app gets nothing in between. It never has to check for one.

## While nobody reads

An app that does not need the tree for a while calls `Pause()`, and `Resume()` before it
reads again. While paused the guest writes and sends no updates, which is what costs most
in a large page. `OnUpdate` can still come for updates that were on their way.

| # | What | While paused |
|---|---|---|
| 1 | `Resume()` | A snapshot always comes first, also if nothing changed or nothing was paused. `capture_us` says when it was made. It shows the page as the guest knows it then. A page tells its changes at most every 150 ms (350 ms while it loads), so one of the last moment follows in the next delta |
| 2 | Navigation, new geometry, a renderer that crashed | The pause stays. The snapshot after it is that of the new document and geometry |
| 3 | Trees and elements | The guest goes on following the page, so an element that is still there keeps its `generation` |
| 4 | `SendAction` | Works, with the same checks |
| 5 | `Resync()` | Returns true and sends nothing. After `Resume()` every frame is asked, too |
| 6 | Events | Not kept |
| 7 | `OnUnavailable`, `OnClosed` | Come as always |

The calls take effect in their order, and the last one counts. `Pause()` before `Start` is
refused. Accessibility stays on in the page, so a screen reader or an agent can go on at once.

## Pages that are still loading

The tree of a page follows its changes from the beginning, also when the load never ends
because one request hangs. While a page is loading, at least 350 ms lie between two
updates of a frame; after that it is 150 ms. What changed meanwhile comes with the next
one. Changes of the focused element, actions and `Resync()` do not wait. A page that
does not change sends nothing.

When the load has ended, one more update has `loaded: true`: when all is there, after
`Stop()` or `window.stop()`, and when the connection broke in the middle of the page.
Chromium does not stop frames from another site together with the page. Such a frame goes
on loading, and its own tree keeps `loaded: false` until it is done.

## Coordinates and focus

Bounds are root-view-relative DIP after native offset-container, scroll and
frame transforms. An unavailable parent transform is explicit through
`bounds_available=false`, not a fabricated screen position. A frame can arrive
before the page around it says where it is; a later update brings its bounds. Apply the same
app presentation transform used for M3 pictures/input: device scale followed
by the app's own view-to-screen placement. Do not apply scroll twice or invent
an independent AX scale/origin. Native popup geometry changes share M3's
geometry generation; actions against an older generation are refused.
The Linux pin's native AX layout bounds are pixels. Alloy applies M3's inverse
scale once before publishing DIP. Geometry changes retire the AX baseline;
bounds remain unavailable until the native root viewport matches M3's actual
pixel dimensions, rather than relabeling old-scale data as new geometry.

Tree focus follows the actual native page/frame. A bridge focus request sends
a native AX action; it does not immediately manufacture a focused state.
AT-SPI text offsets count Unicode code points, while native selection actions
count UTF-16 code units. The app bridge owns that platform conversion.

## Actions and interactions

`SendAction` accepts `default`, `focus`, `blur`, `expand`, `collapse`,
`increment`, `decrement`, `scroll-visible`, the six `scroll-*` directions,
`set-value` and `selection`, with the exact original document, geometry, tree incarnation and
node incarnation from an update. No JavaScript click/focus/value emulation is
used. Chromium's owning RenderFrameHost performs the action after native
membership, live-frame and current-node checks. Retired trees, other views and
replacement documents cannot be reached through an old node identity.

`scroll-visible` brings the element to the closest edge of every scrolling area
around it. An element that is visible already does not move.

The return value is the session's shared per-view interaction ID, or zero when
unqueued. Start the view's stream handler to receive its existing OnInteraction
feed. AX actions have kind `ax`, original source/capture time, actual session
dispatch/refusal time, typed target details and accepted/rejected outcome.
The same allocator/feed serves pointer, key, IME and other extensions. A local
retirement with no observed native receipt remains `cancelled-unobserved`.
Native dispatch acceptance alone is not proof of a page effect.
Element actions, input and editing commands reach the page in the order of their
IDs, see [guest-streaming.md](guest-streaming.md).

The app chooses retention and text/password redaction. Production Alloy stores
no completed interaction, accessibility-event or browsing history in this
connector. Synthetic acceptance fixtures explicitly capture app-side results.

## Verification boundary

`tools/guest_accessibility_probe.py --check tree-actions` exercises the public
SDK against native fixture trees/actions. `--check all` also starts an app-owned
private AT-SPI registry, reference bridge and the installed, unmodified Orca
core. Its modifier initialization uses a private authenticated app-test display
with filesystem sockets/lock files disabled and non-loopback access blocked;
the guest browser receives no display capability. Orca's script
selection/traversal, focus/action utilities and speech
generator consume the actual app objects; a speech-server extension captures
the synthetic utterances on the app side. The browser child receives no
accessibility-bus capability. The windowless driver does not claim desktop
keyboard/device integration, Windows UIA or macOS NSAccessibility support.

Run both Verify and Release in the milestone's assigned cloud guest, together
with native AX/stream tests and guest smoke/blocking. Protected acceptance
remains pending until M2 is merged; developmental checks explicitly accept
main's unavailable filesystem enforcement and make no stronger claim.
