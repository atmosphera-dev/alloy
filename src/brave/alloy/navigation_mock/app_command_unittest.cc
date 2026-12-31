// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// What the navigation commands of a guest's app do to each other and to the page.
#include "base/functional/callback_helpers.h"
#include "base/run_loop.h"
#include "base/test/scoped_feature_list.h"
#include "content/browser/renderer_host/navigation_controller_impl.h"
#include "content/browser/renderer_host/navigation_request.h"
#include "content/browser/renderer_host/navigator.h"
#include "content/public/common/content_features.h"
#include "content/public/test/back_forward_cache_util.h"
#include "content/public/test/mock_render_process_host.h"
#include "content/public/test/navigation_simulator.h"
#include "content/test/navigation_simulator_impl.h"
#include "content/test/test_render_frame_host.h"
#include "content/test/test_render_view_host.h"
#include "content/test/test_web_contents.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace content {
namespace {
using Action = NavigationController::AlloyHistoryAction;

class AppCommandTest : public RenderViewHostImplTestHarness {
 protected:
  const GURL kPage{"https://page.test/"}, kNext{"https://next.test/"}, kLast{"https://last.test/"};

  FrameTreeNode* root() { return contents()->GetPrimaryFrameTree().root(); }
  void Load(const GURL& url, bool by_app = true) {
    NavigationController::LoadURLParams params(url);
    params.transition_type = ui::PAGE_TRANSITION_TYPED;
    if (by_app) params.alloy_on_request_created = base::DoNothing();
    controller().LoadURLWithParams(params);
  }
  // Chromium's own rule against a click that comes twice.
  base::test::ScopedFeatureList drops_repetitions_{features::kIgnoreDuplicateNavs};
  int64_t request() { return root()->navigation_request()->GetNavigationId(); }
  bool Step(Action action) { return controller().AlloyNavigateHistory(action, base::DoNothing()); }
  bool IgnoresPage(bool gesture) { return Navigator::ShouldIgnoreIncomingRendererRequest(root(), gesture); }
  void AskBeforeLeaving() {
    main_test_rfh()->SuddenTerminationDisablerChanged(
        true, blink::mojom::SuddenTerminationDisablerType::kBeforeUnloadHandler);
  }
  void Die() {
    static_cast<MockRenderProcessHost*>(main_test_rfh()->GetProcess())->SimulateCrash();
    base::RunLoop().RunUntilIdle();
  }
  // A page whose frame has moved once, so that a step back only moves the frame.
  void ShowPageWithMovedFrame() {
    NavigateAndCommit(kPage);
    auto* frame = main_test_rfh()->AppendChild("frame");
    frame = static_cast<TestRenderFrameHost*>(
        NavigationSimulator::NavigateAndCommitFromDocument(GURL("https://page.test/first"), frame));
    // Without this a step back skips what the page did by itself.
    main_test_rfh()->ActivateUserActivation(blink::mojom::UserActivationNotificationType::kTest,
                                            /*sticky_only=*/true);
    NavigationSimulator::NavigateAndCommitFromDocument(GURL("https://page.test/second"), frame);
    ASSERT_EQ(controller().GetEntryCount(), 2);
    ASSERT_TRUE(controller().CanGoBack());
  }
};

TEST_F(AppCommandTest, TheSameAddressTwiceStartsTwice) {
  NavigateAndCommit(kPage);
  Load(kNext, /*by_app=*/false);
  const int64_t of_the_browser = request();
  Load(kNext, /*by_app=*/false);
  EXPECT_EQ(request(), of_the_browser);
  Load(kLast);
  const int64_t of_the_app = request();
  Load(kLast);
  EXPECT_NE(request(), of_the_app);
}

TEST_F(AppCommandTest, ThePageDoesNotReplaceIt) {
  NavigateAndCommit(kPage);
  EXPECT_FALSE(IgnoresPage(true));
  Load(kNext);
  EXPECT_TRUE(IgnoresPage(false));
  EXPECT_TRUE(IgnoresPage(true));
  // Also when it waits for its commit and is no longer the request of the frame.
  auto next = NavigationSimulator::CreateFromPending(controller());
  next->ReadyToCommit();
  EXPECT_FALSE(root()->navigation_request());
  EXPECT_TRUE(IgnoresPage(true));
  next->Commit();
  EXPECT_FALSE(IgnoresPage(true));
}

TEST_F(AppCommandTest, OtherNavigationsOfTheBrowserKeepTheirRule) {
  NavigateAndCommit(kPage);
  Load(kNext, /*by_app=*/false);
  EXPECT_TRUE(IgnoresPage(false));
  EXPECT_FALSE(IgnoresPage(true));
}

TEST_F(AppCommandTest, AStepInAFrameEndsTheNavigationOfThePage) {
  ShowPageWithMovedFrame();
  Load(kNext);
  ASSERT_TRUE(root()->navigation_request());
  EXPECT_TRUE(Step(Action::kBack));
  EXPECT_FALSE(root()->navigation_request());
  EXPECT_TRUE(root()->child_at(0)->navigation_request());
}

TEST_F(AppCommandTest, AStepInAFrameOfAPageThatGoesComesBackToThePage) {
  ShowPageWithMovedFrame();
  Load(kNext);
  auto next = NavigationSimulator::CreateFromPending(controller());
  next->ReadyToCommit();
  EXPECT_TRUE(Step(Action::kBack));
  ASSERT_TRUE(root()->navigation_request());
  EXPECT_EQ(root()->navigation_request()->GetURL(), kPage);
  EXPECT_FALSE(root()->navigation_request()->IsSameDocument());
}

// Chromium sees to this one by itself, and the app relies on it.
TEST_F(AppCommandTest, AStepWithinAPageThatGoesComesBackToThePage) {
  NavigateAndCommit(kPage);
  NavigateAndCommit(kPage.Resolve("#place"));
  Load(kNext);
  auto next = NavigationSimulator::CreateFromPending(controller());
  next->ReadyToCommit();
  EXPECT_TRUE(Step(Action::kBack));
  ASSERT_TRUE(root()->navigation_request());
  EXPECT_EQ(root()->navigation_request()->GetURL(), kPage);
  EXPECT_FALSE(root()->navigation_request()->IsSameDocument());
}

TEST_F(AppCommandTest, ItGoesOnWhenThePageThatItAskedIsGone) {
  NavigateAndCommit(kPage);
  Load(kNext);
  auto next = NavigationSimulator::CreateFromPending(controller());
  next->ReadyToCommit();
  AskBeforeLeaving();
  Load(kLast);
  ASSERT_EQ(root()->navigation_request()->state(), NavigationRequest::WAITING_FOR_RENDERER_RESPONSE);
  next->Commit();
  base::RunLoop().RunUntilIdle();
  ASSERT_TRUE(root()->navigation_request());
  EXPECT_EQ(root()->navigation_request()->GetURL(), kLast);
  EXPECT_GT(root()->navigation_request()->state(), NavigationRequest::WAITING_FOR_RENDERER_RESPONSE);
}

TEST_F(AppCommandTest, ItGoesOnWhenThePageDies) {
  const GURL other = kPage.Resolve("other");  // Of the same site, so in the same process.
  for (const bool asks : {false, true}) {
    NavigateAndCommit(kPage);
    if (asks) AskBeforeLeaving();
    Load(other);
    ASSERT_EQ(root()->navigation_request()->state() == NavigationRequest::WAITING_FOR_RENDERER_RESPONSE, asks);
    const int64_t before = request();
    Die();
    ASSERT_TRUE(root()->navigation_request()) << asks;
    EXPECT_EQ(request(), before);
    EXPECT_GT(root()->navigation_request()->state(), NavigationRequest::WAITING_FOR_RENDERER_RESPONSE);
    NavigationSimulator::CreateFromPending(controller())->Commit();
    EXPECT_EQ(contents()->GetLastCommittedURL(), other);
  }
}

class CachedPageTest : public AppCommandTest {
 protected:
  CachedPageTest() {
    cache_.InitWithFeaturesAndParameters(GetDefaultEnabledBackForwardCacheFeaturesForTesting(),
                                         GetDefaultDisabledBackForwardCacheFeaturesForTesting());
  }
  // Goes back to a page in the cache, and the cache drops it before it is shown.
  void GoBackToADroppedPage() {
    NavigateAndCommit(kPage);
    RenderFrameHostImpl* cached = main_test_rfh();
    NavigateAndCommit(kNext);
    ASSERT_TRUE(cached->IsInBackForwardCache());
    ASSERT_TRUE(Step(Action::kBack));
    ASSERT_TRUE(root()->navigation_request()->IsServedFromBackForwardCache());
    cached->EvictFromBackForwardCacheWithReason(
        BackForwardCacheMetrics::NotRestoredReason::kRendererProcessKilled);
    ASSERT_FALSE(root()->navigation_request());
    ASSERT_TRUE(root()->IsBeginningAlloyAppCommandAgain());
  }

 private:
  base::test::ScopedFeatureList cache_;
};

TEST_F(CachedPageTest, TheCommandLoadsADroppedPageAgain) {
  GoBackToADroppedPage();
  EXPECT_TRUE(IgnoresPage(true));
  base::RunLoop().RunUntilIdle();
  ASSERT_TRUE(root()->navigation_request());
  EXPECT_TRUE(root()->navigation_request()->is_alloy_app_command());
  EXPECT_FALSE(root()->IsBeginningAlloyAppCommandAgain());
}

TEST_F(CachedPageTest, StopAlsoEndsACommandThatIsAboutToBeginAgain) {
  GoBackToADroppedPage();
  contents()->Stop();
  EXPECT_FALSE(root()->IsBeginningAlloyAppCommandAgain());
  base::RunLoop().RunUntilIdle();
  EXPECT_FALSE(root()->navigation_request());
}

TEST_F(AppCommandTest, OtherNavigationsOfTheBrowserEndWhenThePageDies) {
  NavigateAndCommit(kPage);
  Load(kPage.Resolve("other"), /*by_app=*/false);
  Die();
  EXPECT_FALSE(root()->navigation_request());
}
}  // namespace
}  // namespace content
