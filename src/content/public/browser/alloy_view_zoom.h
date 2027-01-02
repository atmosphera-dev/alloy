// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_PUBLIC_BROWSER_ALLOY_VIEW_ZOOM_H_
#define CONTENT_PUBLIC_BROWSER_ALLOY_VIEW_ZOOM_H_

#include <optional>

#include "content/common/content_export.h"

namespace content {
class RenderFrameHost;
class WebContents;

// A page size that belongs to one view, whatever site it shows. It lives in the WebContents
// and nowhere else. While it is on, the view neither reads nor changes the zoom levels of
// sites: HostZoomMap's static functions and GetPendingZoomLevel() take the level from here, so
// each document has it before it is laid out.

// Turned on, the view starts at the default size. Turned off, the levels of the sites count
// again. Setting what is already set changes nothing.
CONTENT_EXPORT void SetAlloyZoomPerView(WebContents& view, bool per_view);
// A popup takes over the mode of its opener, but not the size.
void InheritAlloyZoomPerView(WebContents& opener, WebContents& popup);

// The level of the view that `frame` is in, or nothing while the mode is off. Content of a
// guest view inside the page has a zoom of its own and is left alone.
CONTENT_EXPORT std::optional<double> AlloyViewZoomLevel(RenderFrameHost* frame);
// Returns false, and does nothing, where AlloyViewZoomLevel() has no level.
CONTENT_EXPORT bool SetAlloyViewZoomLevel(RenderFrameHost* frame, double level);

}  // namespace content

#endif  // CONTENT_PUBLIC_BROWSER_ALLOY_VIEW_ZOOM_H_
