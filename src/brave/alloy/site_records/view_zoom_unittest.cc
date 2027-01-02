// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// A page size that belongs to one view, next to views that go by their sites.
#include "content/public/browser/alloy_view_zoom.h"

#include "base/test/bind.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "chrome/browser/ui/zoom/chrome_zoom_level_prefs.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "components/zoom/page_zoom.h"
#include "components/zoom/zoom_controller.h"
#include "content/public/browser/host_zoom_map.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "content/public/common/page_zoom.h"
#include "content/public/test/navigation_simulator.h"
#include "content/public/test/web_contents_tester.h"
#include "net/base/net_errors.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::site_records {
namespace {
using content::HostZoomMap;
using zoom::ZoomController;

class ViewZoomTest : public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();
    ZoomController::CreateForWebContents(web_contents());
    peer_ = MakeView();
  }
  void TearDown() override {
    peer_.reset();
    ChromeRenderViewHostTestHarness::TearDown();
  }
  std::unique_ptr<content::WebContents> MakeView() {
    auto view = CreateTestWebContents();
    ZoomController::CreateForWebContents(view.get());
    return view;
  }
  static void Show(content::WebContents* view, const GURL& url) {
    content::NavigationSimulator::NavigateAndCommitFromBrowser(view, url);
  }
  static double Size(content::WebContents* view) {
    const double level = ZoomController::FromWebContents(view)->GetZoomLevel();
    EXPECT_DOUBLE_EQ(level, HostZoomMap::GetZoomLevel(view));
    return level;
  }
  static bool SetSize(content::WebContents* view, double level) {
    return ZoomController::FromWebContents(view)->SetZoomLevel(level);
  }
  HostZoomMap* sites() { return HostZoomMap::GetDefaultForBrowserContext(profile()); }

  const GURL site_{"https://alpha.test/page"}, other_{"https://beta.test/page"};
  std::unique_ptr<content::WebContents> peer_;
};

TEST_F(ViewZoomTest, TheSizeStaysWithTheViewOnEverySite) {
  content::SetAlloyZoomPerView(*web_contents(), true);
  // Before the first page, too.
  ASSERT_TRUE(SetSize(web_contents(), 2.0));
  Show(web_contents(), site_);
  Show(peer_.get(), site_);
  EXPECT_DOUBLE_EQ(2.0, Size(web_contents()));
  EXPECT_DOUBLE_EQ(0.0, Size(peer_.get()));
  Show(web_contents(), other_);
  EXPECT_DOUBLE_EQ(2.0, Size(web_contents()));
  auto failed = content::NavigationSimulator::CreateBrowserInitiated(
      GURL("https://gone.test/"), web_contents());
  failed->Fail(net::ERR_NAME_NOT_RESOLVED);
  failed->CommitErrorPage();
  EXPECT_DOUBLE_EQ(2.0, Size(web_contents()));
  zoom::PageZoom::Zoom(web_contents(), content::PAGE_ZOOM_RESET);
  EXPECT_DOUBLE_EQ(0.0, Size(web_contents()));
  EXPECT_TRUE(sites()->GetAllZoomLevels().empty());
}

TEST_F(ViewZoomTest, SizesOfSitesAreNeitherUsedNorChanged) {
  Show(web_contents(), site_);
  Show(peer_.get(), site_);
  ASSERT_TRUE(SetSize(peer_.get(), 1.0));
  EXPECT_DOUBLE_EQ(1.0, Size(web_contents()));
  content::SetAlloyZoomPerView(*web_contents(), true);
  EXPECT_DOUBLE_EQ(0.0, Size(web_contents()));
  ASSERT_TRUE(SetSize(web_contents(), 3.0));
  EXPECT_DOUBLE_EQ(1.0, Size(peer_.get()));
  ASSERT_TRUE(SetSize(peer_.get(), 1.5));
  EXPECT_DOUBLE_EQ(3.0, Size(web_contents()));
  content::SetAlloyZoomPerView(*web_contents(), false);
  EXPECT_DOUBLE_EQ(1.5, Size(web_contents()));
  ASSERT_EQ(1u, sites()->GetAllZoomLevels().size());
  EXPECT_DOUBLE_EQ(1.5, sites()->GetAllZoomLevels()[0].zoom_level);
}

TEST_F(ViewZoomTest, AnUntouchedSizeIsTheDefaultAndOneThatWasSetIsNot) {
  content::SetAlloyZoomPerView(*web_contents(), true);
  Show(web_contents(), site_);
  // Where an app or the user sets it. The map of the sites follows.
  profile()->GetZoomLevelPrefs()->SetDefaultZoomLevelPref(0.5);
  EXPECT_DOUBLE_EQ(0.5, Size(web_contents()));
  ASSERT_TRUE(SetSize(web_contents(), 2.0));
  profile()->GetZoomLevelPrefs()->SetDefaultZoomLevelPref(1.0);
  EXPECT_DOUBLE_EQ(2.0, Size(web_contents()));
  // Once more changes nothing.
  content::SetAlloyZoomPerView(*web_contents(), true);
  EXPECT_DOUBLE_EQ(2.0, Size(web_contents()));
}

TEST_F(ViewZoomTest, AnOlderSizeOfThePageAloneDoesNotCount) {
  Show(web_contents(), site_);
  const auto page = web_contents()->GetPrimaryMainFrame()->GetGlobalId();
  sites()->SetTemporaryZoomLevel(page, 1.0);
  ASSERT_TRUE(sites()->UsesTemporaryZoomLevel(page));
  content::SetAlloyZoomPerView(*web_contents(), true);
  // Otherwise the page would not be told of a new default.
  EXPECT_FALSE(sites()->UsesTemporaryZoomLevel(page));
  EXPECT_DOUBLE_EQ(0.0, Size(web_contents()));
}

TEST_F(ViewZoomTest, AChangeIsToldAsOneThatNobodyStores) {
  content::SetAlloyZoomPerView(*web_contents(), true);
  Show(web_contents(), site_);
  int told = 0;
  auto subscription = sites()->AddZoomLevelChangedCallback(
      base::BindLambdaForTesting([&](const HostZoomMap::ZoomLevelChange& change) {
        ++told;
        EXPECT_EQ(HostZoomMap::ZOOM_CHANGED_TEMPORARY_ZOOM, change.mode);
        EXPECT_DOUBLE_EQ(2.0, change.zoom_level);
      }));
  ASSERT_TRUE(SetSize(web_contents(), 2.0));
  EXPECT_EQ(1, told);
}

TEST_F(ViewZoomTest, APopupTakesOverTheModeButNotTheSize) {
  Show(peer_.get(), other_);
  ASSERT_TRUE(SetSize(peer_.get(), 1.5));
  auto popup = MakeView();
  content::InheritAlloyZoomPerView(*web_contents(), *popup);
  Show(popup.get(), other_);
  EXPECT_DOUBLE_EQ(1.5, Size(popup.get()));
  content::SetAlloyZoomPerView(*web_contents(), true);
  ASSERT_TRUE(SetSize(web_contents(), 2.0));
  popup = MakeView();
  content::InheritAlloyZoomPerView(*web_contents(), *popup);
  Show(popup.get(), other_);
  EXPECT_DOUBLE_EQ(0.0, Size(popup.get()));
  ASSERT_TRUE(SetSize(popup.get(), 3.0));
  EXPECT_DOUBLE_EQ(2.0, Size(web_contents()));
  EXPECT_DOUBLE_EQ(1.5, Size(peer_.get()));
}

// The size of a stateless view after its next page, with the mode or without it.
class StatelessViewZoomTest : public ViewZoomTest, public testing::WithParamInterface<bool> {};
INSTANTIATE_TEST_SUITE_P(PerView, StatelessViewZoomTest, testing::Bool());

TEST_P(StatelessViewZoomTest, StaysOnTheNextPageOnlyWithTheMode) {
  Show(web_contents(), site_);
  // Chrome's test profile cannot begin a commit once it is stateless.
  auto next = content::NavigationSimulator::CreateBrowserInitiated(other_, web_contents());
  next->ReadyToCommit();
  RequestContextPolicy::AttachStateless(*profile(), NetworkState::kKeep);
  content::SetAlloyZoomPerView(*web_contents(), GetParam());
  ASSERT_TRUE(SetSize(web_contents(), 2.0));
  EXPECT_DOUBLE_EQ(2.0, Size(web_contents()));
  next->Commit();
  EXPECT_DOUBLE_EQ(GetParam() ? 2.0 : 0.0, Size(web_contents()));
}
}  // namespace
}  // namespace alloy::site_records
