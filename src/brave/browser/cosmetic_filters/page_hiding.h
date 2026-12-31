// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_BROWSER_COSMETIC_FILTERS_PAGE_HIDING_H_
#define BRAVE_BROWSER_COSMETIC_FILTERS_PAGE_HIDING_H_

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "third_party/blink/public/mojom/frame/lifecycle.mojom-forward.h"

namespace cosmetic_filters {

// Knows when the first round of hiding of the page in the view is over.
//
// Each frame tells it when its document is parsed, when it has hidden what the
// lists name, and when that has been drawn. The round of the page is over when
// the main document has hidden, and all frames that were parsed by then. A
// frame that is still parsing is not waited for, and one that is gone neither.
class PageHiding : public content::WebContentsObserver,
                   public content::WebContentsUserData<PageHiding> {
 public:
  ~PageHiding() override;

  // The questions for |main|, the main document of the page in the view.
  bool IsOver(content::RenderFrameHost& main) const;
  // Whether pictures from now on show the page after the round. Frames that
  // nobody can see do not count: they may never draw.
  bool IsDrawn(content::RenderFrameHost& main);

  // What the frames tell.
  void Hidden(content::RenderFrameHost& frame);
  void Drawn(content::RenderFrameHost& frame);

  // content::WebContentsObserver:
  void DOMContentLoaded(content::RenderFrameHost* frame) override;
  void DidFinishNavigation(content::NavigationHandle* navigation) override;
  void RenderFrameDeleted(content::RenderFrameHost* frame) override;
  void RenderFrameHostStateChanged(
      content::RenderFrameHost* frame,
      content::RenderFrameHost::LifecycleState before,
      content::RenderFrameHost::LifecycleState now) override;
  void OnFrameVisibilityChanged(content::RenderFrameHost* frame,
                                blink::mojom::FrameVisibility) override;

 private:
  friend content::WebContentsUserData<PageHiding>;
  // |changed| runs when an answer above may have become true.
  PageHiding(content::WebContents* contents, base::RepeatingClosure changed);
  // The main document has hidden. Decides which frames are waited for.
  void CountFrames(content::RenderFrameHost& main);
  void Over(content::WeakDocumentPtr main);
  bool Owns(content::RenderFrameHost& frame) const;

  const base::RepeatingClosure changed_;
  base::WeakPtrFactory<PageHiding> weak_{this};
  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

}  // namespace cosmetic_filters
#endif  // BRAVE_BROWSER_COSMETIC_FILTERS_PAGE_HIDING_H_
