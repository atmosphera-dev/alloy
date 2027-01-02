// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/public/browser/alloy_view_zoom.h"

#include <memory>

#include "base/supports_user_data.h"
#include "content/browser/host_zoom_map_impl.h"
#include "content/browser/web_contents/web_contents_impl.h"
#include "content/public/browser/render_frame_host.h"

namespace content {
namespace {
const char kViewZoomKey = 0;

struct ViewZoom final : base::SupportsUserData::Data {
  // Empty until the embedder sets one, so a changed default still counts.
  std::optional<double> level;
};

ViewZoom* GetViewZoom(WebContents& view) {
  return static_cast<ViewZoom*>(view.GetUserData(&kViewZoomKey));
}

ViewZoom* GetViewZoom(RenderFrameHost* frame) {
  if (!frame || frame->GetOutermostMainFrame() != frame->GetOutermostMainFrameOrEmbedder()) {
    return nullptr;
  }
  auto* view = WebContents::FromRenderFrameHost(frame);
  return view ? GetViewZoom(*view) : nullptr;
}

// Pages that wait must not show the old size first. Alloy prerenders nothing and keeps no page
// with its embedded state in the back/forward cache. If that changes, a page that comes back
// from there asks for its level when it is shown again.
void UpdatePages(WebContents& view) {
  auto& contents = static_cast<WebContentsImpl&>(view);
  view.ForEachRenderFrameHost([&contents](RenderFrameHost* frame) {
    if (!frame->GetParentOrOuterDocumentOrEmbedder() &&
        !frame->IsInLifecycleState(RenderFrameHost::LifecycleState::kInBackForwardCache)) {
      contents.UpdateZoom(frame->GetGlobalId());
    }
  });
  auto* frame = view.GetPrimaryMainFrame();
  static_cast<HostZoomMapImpl*>(HostZoomMap::GetForWebContents(&view))
      ->NotifyAlloyViewZoomChanged(frame->GetGlobalId());
}
}  // namespace

void SetAlloyZoomPerView(WebContents& view, bool per_view) {
  if (per_view == !!GetViewZoom(view)) return;
  if (per_view) {
    view.SetUserData(&kViewZoomKey, std::make_unique<ViewZoom>());
  } else {
    view.RemoveUserData(&kViewZoomKey);
  }
  UpdatePages(view);
}

void InheritAlloyZoomPerView(WebContents& opener, WebContents& popup) {
  if (GetViewZoom(opener)) SetAlloyZoomPerView(popup, true);
}

std::optional<double> AlloyViewZoomLevel(RenderFrameHost* frame) {
  auto* zoom = GetViewZoom(frame);
  if (!zoom) return std::nullopt;
  return zoom->level ? *zoom->level
                     : HostZoomMap::Get(frame->GetSiteInstance())->GetDefaultZoomLevel();
}

bool SetAlloyViewZoomLevel(RenderFrameHost* frame, double level) {
  auto* zoom = GetViewZoom(frame);
  if (!zoom) return false;
  zoom->level = level;
  UpdatePages(*WebContents::FromRenderFrameHost(frame));
  return true;
}
}  // namespace content
