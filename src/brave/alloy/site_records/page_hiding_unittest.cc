// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// The first round of hiding of a page is over when its main document has hidden
// what the lists name, and every frame that was parsed by then.
#include "brave/browser/cosmetic_filters/page_hiding.h"

#include "base/test/bind.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "content/browser/renderer_host/render_frame_host_impl.h"
#include "content/public/browser/web_contents.h"
#include "content/public/test/navigation_simulator.h"
#include "content/public/test/test_renderer_host.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace cosmetic_filters {
namespace {
using content::RenderFrameHost;
using content::RenderFrameHostTester;

class PageHidingTest : public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();
    PageHiding::CreateForWebContents(
        web_contents(), base::BindLambdaForTesting([&] { ++changes_; }));
    NavigateAndCommit(GURL("https://page.invalid/"));
  }
  PageHiding& page() { return *PageHiding::FromWebContents(web_contents()); }
  RenderFrameHost* AddFrame() {
    auto navigation = content::NavigationSimulator::CreateRendererInitiated(
        GURL("https://frame.invalid/"),
        RenderFrameHostTester::For(main_rfh())->AppendChild("frame"));
    navigation->SetKeepLoading(true);  // Otherwise it is parsed at once.
    navigation->Commit();
    return navigation->GetFinalRenderFrameHost();
  }
  void Parse(RenderFrameHost* frame) { page().DOMContentLoaded(frame); }
  bool Over() {
    task_environment()->RunUntilIdle();
    return page().IsOver(*main_rfh());
  }
  bool Drawn() { return page().IsDrawn(*main_rfh()); }
  int changes_ = 0;
};

TEST_F(PageHidingTest, APageAloneIsOverWithItsOwnWord) {
  Parse(main_rfh());
  EXPECT_FALSE(Over());
  const int before = changes_;
  page().Hidden(*main_rfh());
  EXPECT_LT(before, changes_);
  EXPECT_TRUE(Over());
  EXPECT_FALSE(Drawn());
  page().Drawn(*main_rfh());
  EXPECT_TRUE(Drawn());
}

TEST_F(PageHidingTest, AFrameThatWasParsedIsWaitedFor) {
  auto* frame = AddFrame();
  Parse(frame);
  Parse(main_rfh());
  page().Hidden(*main_rfh());
  EXPECT_FALSE(Over());
  page().Hidden(*frame);
  EXPECT_TRUE(Over());
  page().Drawn(*main_rfh());
  EXPECT_FALSE(Drawn());
  page().Drawn(*frame);
  EXPECT_TRUE(Drawn());
}

TEST_F(PageHidingTest, AFrameThatIsStillParsingIsNotWaitedFor) {
  auto* frame = AddFrame();
  Parse(main_rfh());
  page().Hidden(*main_rfh());
  EXPECT_TRUE(Over());
  // What it says later changes nothing, and nobody waits for its pictures.
  Parse(frame);
  EXPECT_TRUE(Over());
  page().Drawn(*main_rfh());
  EXPECT_TRUE(Drawn());
}

TEST_F(PageHidingTest, AFrameThatGoesAwayEndsTheWaiting) {
  for (const bool navigates : {true, false}) {
    NavigateAndCommit(GURL("https://page.invalid/again"));
    auto* frame = AddFrame();
    Parse(frame);
    Parse(main_rfh());
    page().Hidden(*main_rfh());
    page().Drawn(*main_rfh());
    EXPECT_FALSE(Over()) << navigates;
    if (navigates) {
      content::NavigationSimulator::NavigateAndCommitFromDocument(
          GURL("https://other.invalid/"), frame);
    } else {
      RenderFrameHostTester::For(frame)->Detach();
    }
    EXPECT_TRUE(Over()) << navigates;
    EXPECT_TRUE(Drawn()) << navigates;
  }
}

TEST_F(PageHidingTest, AFrameThatNobodySeesNeedNotDraw) {
  auto* frame = AddFrame();
  Parse(frame);
  page().Hidden(*frame);
  Parse(main_rfh());
  page().Hidden(*main_rfh());
  page().Drawn(*main_rfh());
  EXPECT_TRUE(Over());
  EXPECT_FALSE(Drawn());
  static_cast<blink::mojom::LocalFrameHost*>(
      static_cast<content::RenderFrameHostImpl*>(frame))
      ->VisibilityChanged(blink::mojom::FrameVisibility::kNotRendered);
  EXPECT_TRUE(Drawn());
}

TEST_F(PageHidingTest, EveryDocumentStartsAnew) {
  Parse(main_rfh());
  page().Hidden(*main_rfh());
  page().Drawn(*main_rfh());
  EXPECT_TRUE(Over());
  EXPECT_TRUE(Drawn());
  NavigateAndCommit(GURL("https://page.invalid/next"));
  EXPECT_FALSE(Over());
  EXPECT_FALSE(Drawn());
}
}  // namespace
}  // namespace cosmetic_filters
