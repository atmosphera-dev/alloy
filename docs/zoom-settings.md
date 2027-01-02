# Native zoom configuration

`ChromeZoomLevelPrefs` owns the bidirectional projection between native zoom
preferences and its partition's `HostZoomMap`. The same preference observers
handle external preference replacement, encrypted record retirement, and the
native default setter. There is no deletion-only cache-clearing path.

The map's `ReplacePersistentZoomLevels` installs the complete default and host
configuration before notifying consumers. Scheme-specific and temporary frame
overrides remain separate. Preference-derived events carry provenance: they do
not write themselves back or replace stored timestamps, while a new native
action inside an observer remains an ordinary persistable action.

Host-event delivery derives current values separately for each observer, so a
nested replacement cannot leave later observers with obsolete positive values.
Callback-list storage survives synchronous owner retirement; weak adapters stop
further delivery to retired owners. Default changes have one notification owner.

Encrypted persistence and generation checks remain in `SitePrefStore`; the
native map does not acquire keys or create a second preference store. Live
document/worker teardown and encrypted CEF context admission are separate parts
of the owning profile lifecycle.

## A page size that belongs to one view

By default a size set with `CefBrowserHost::SetZoomLevel` belongs to the site: other
views on it change too, and an encrypted profile stores it. In a stateless context
it belongs to one page and is gone with the next.

`AlloySetZoomPerView(host, true)` in `include/alloy/alloy_view.h` gives one view a
size of its own, in all three kinds of context:

| # | Situation | Size |
|---|---|---|
| 1 | The mode is turned on | The default size |
| 2 | Reload, a new page or site, Back and Forward, an error page | Stays |
| 3 | Frames of other sites in the page | That of the view |
| 4 | The page's process crashed and the page was loaded again | Stays |
| 5 | Another view on the same site | Not affected |
| 6 | A popup that a page of this view opens, also with `noopener` and when its opener is closed by then | The popup has the mode too, and starts at the default size |
| 7 | The mode is turned off | The sizes of the sites count again |

`SetZoomLevel`, `GetZoomLevel`, `Zoom` and `CanZoom` mean the view while the mode is
on. `SetZoomLevel` then works before the first page too. Call both in
`OnAfterCreated`, and the first picture already has the size.

Nothing is stored: no preference and no site record. The size ends with the view.
Sizes that were stored for sites stay stored, and the view ignores them.

The size lives in the view's `WebContents` (`content/public/browser/alloy_view_zoom.h`).
The one place where Chromium asks for the zoom level of a page before its layout,
`WebContentsImpl::GetPendingZoomLevel`, answers with it, so no page has to be changed
after it was drawn. The map of the sites is not touched.
