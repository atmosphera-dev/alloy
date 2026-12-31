// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/browser/cosmetic_filters/page_hiding.h"

#include <utility>
#include <vector>

#include "base/barrier_closure.h"
#include "base/feature_list.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/task/bind_post_task.h"
#include "brave/components/brave_shields/core/common/features.h"
#include "content/browser/renderer_host/render_frame_host_impl.h"
#include "content/public/browser/document_user_data.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/weak_document_ptr.h"
#include "third_party/blink/public/mojom/frame/lifecycle.mojom.h"

namespace cosmetic_filters {
namespace {

// What one document has told. It goes with the document.
class DocumentHiding : public content::DocumentUserData<DocumentHiding> {
 public:
  bool parsed = false;
  bool hidden = false;
  bool drawn = false;
  // Whether it belongs to the first round of its page.
  bool counted = false;
  // For a main document: the round of its page is over.
  bool over = false;
  // Runs when nobody has to wait for this document any more.
  base::ScopedClosureRunner awaited;

 private:
  explicit DocumentHiding(content::RenderFrameHost* frame)
      : DocumentUserData(frame) {}
  friend content::DocumentUserData<DocumentHiding>;
  DOCUMENT_USER_DATA_KEY_DECL();
};
DOCUMENT_USER_DATA_KEY_IMPL(DocumentHiding);

DocumentHiding& Get(content::RenderFrameHost& frame) {
  return *DocumentHiding::GetOrCreateForCurrentDocument(&frame);
}

bool CanBeSeen(content::RenderFrameHost& frame) {
  return static_cast<content::RenderFrameHostImpl&>(frame).visibility() ==
         blink::mojom::FrameVisibility::kRenderedInViewport;
}

}  // namespace

PageHiding::PageHiding(content::WebContents* contents,
                       base::RepeatingClosure changed)
    : WebContentsObserver(contents),
      WebContentsUserData(*contents),
      changed_(std::move(changed)) {}

PageHiding::~PageHiding() = default;

bool PageHiding::Owns(content::RenderFrameHost& frame) const {
  return content::WebContents::FromRenderFrameHost(&frame) == web_contents();
}

bool PageHiding::IsOver(content::RenderFrameHost& main) const {
  auto* document = DocumentHiding::GetForCurrentDocument(&main);
  return document && document->over;
}

bool PageHiding::IsDrawn(content::RenderFrameHost& main) {
  if (!IsOver(main)) {
    return false;
  }
  bool drawn = true;
  main.ForEachRenderFrameHost([&](content::RenderFrameHost* frame) {
    auto* document = DocumentHiding::GetForCurrentDocument(frame);
    if (!document || !document->counted || document->drawn || !Owns(*frame)) {
      return;
    }
    if (frame == &main || (frame->IsRenderFrameLive() && CanBeSeen(*frame))) {
      drawn = false;
    }
  });
  return drawn;
}

void PageHiding::Hidden(content::RenderFrameHost& frame) {
  auto& document = Get(frame);
  document.hidden = true;
  document.awaited.RunAndReset();
  // Has the frame drawn, also when nothing in it has changed. It tells when.
  frame.InsertVisualStateCallback(base::DoNothing());
  if (frame.IsInPrimaryMainFrame()) {
    CountFrames(frame);
  }
}

void PageHiding::Drawn(content::RenderFrameHost& frame) {
  Get(frame).drawn = true;
  changed_.Run();
}

void PageHiding::CountFrames(content::RenderFrameHost& main) {
  if (std::exchange(Get(main).counted, true)) {
    return;
  }
  std::vector<DocumentHiding*> open;
  main.ForEachRenderFrameHost([&](content::RenderFrameHost* frame) {
    auto* document = DocumentHiding::GetForCurrentDocument(frame);
    if (frame == &main || !document || !Owns(*frame) ||
        !frame->IsRenderFrameLive() ||
        !(document->parsed || document->hidden)) {
      return;
    }
    document->counted = true;
    if (!document->hidden) {
      open.push_back(document);
    }
  });
  auto over = base::BindOnce(&PageHiding::Over, weak_.GetWeakPtr(),
                             main.GetWeakDocumentPtr());
  if (open.empty()) {
    std::move(over).Run();
    return;
  }
  // The last of them can end this while the tree of frames changes.
  const auto one = base::BarrierClosure(
      open.size(), base::BindPostTaskToCurrentDefault(std::move(over)));
  for (auto* document : open) {
    document->awaited = base::ScopedClosureRunner(one);
  }
}

void PageHiding::Over(content::WeakDocumentPtr main) {
  if (auto* frame = main.AsRenderFrameHostIfValid()) {
    Get(*frame).over = true;
    changed_.Run();
  }
}

void PageHiding::DOMContentLoaded(content::RenderFrameHost* frame) {
  Get(*frame).parsed = true;
  if (!base::FeatureList::IsEnabled(
          brave_shields::features::kBraveAdblockCosmeticFiltering)) {
    // Nobody hides anything, so nobody will tell.
    Hidden(*frame);
    Drawn(*frame);
  }
}

void PageHiding::DidFinishNavigation(content::NavigationHandle* navigation) {
  if (!navigation->HasCommitted() || navigation->IsSameDocument()) {
    return;
  }
  // A page that was prepared in the background has told everything already.
  if (navigation->IsInPrimaryMainFrame() &&
      Get(*navigation->GetRenderFrameHost()).hidden) {
    CountFrames(*navigation->GetRenderFrameHost());
  }
  changed_.Run();
}

void PageHiding::RenderFrameDeleted(content::RenderFrameHost* frame) {
  if (auto* document = DocumentHiding::GetForCurrentDocument(frame)) {
    document->awaited.RunAndReset();
  }
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(
                     [](base::WeakPtr<PageHiding> self) {
                       if (self) {
                         self->changed_.Run();
                       }
                     },
                     weak_.GetWeakPtr()));
}

void PageHiding::RenderFrameHostStateChanged(
    content::RenderFrameHost* frame,
    content::RenderFrameHost::LifecycleState,
    content::RenderFrameHost::LifecycleState now) {
  // When it returns, the view shows the page before it until it has drawn.
  if (now == content::RenderFrameHost::LifecycleState::kInBackForwardCache) {
    if (auto* document = DocumentHiding::GetForCurrentDocument(frame)) {
      document->drawn = false;
    }
  }
}

void PageHiding::OnFrameVisibilityChanged(content::RenderFrameHost*,
                                          blink::mojom::FrameVisibility) {
  changed_.Run();
}

WEB_CONTENTS_USER_DATA_KEY_IMPL(PageHiding);

}  // namespace cosmetic_filters
