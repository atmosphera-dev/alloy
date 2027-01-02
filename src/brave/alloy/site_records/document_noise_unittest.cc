// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Which pages have a noise identity that passes with them, and which the one of their site.
#include "content/public/browser/alloy_document_identity.h"

#include <optional>

#include "brave/alloy/site_records/request_context_policy.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/test/mock_navigation_handle.h"
#include "content/public/test/navigation_simulator.h"
#include "content/public/test/test_renderer_host.h"
#include "net/base/net_errors.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::site_records {
namespace {
using content::AlloyNoisePassesWithPage;
using content::AlloyPendingNoiseIdentity;
using content::AlloyRequestNoiseIdentity;
using content::NavigationSimulator;

// Asks when Shields does: the navigation is about to commit.
class ReadyObserver final : public content::WebContentsObserver {
 public:
  explicit ReadyObserver(content::WebContents* contents) : WebContentsObserver(contents) {}
  void ReadyToCommitNavigation(content::NavigationHandle* navigation) override {
    passes = AlloyNoisePassesWithPage(navigation);
    token = content::AlloyDocumentNoiseIdentityForNavigation(navigation);
    pending = AlloyPendingNoiseIdentity(navigation, navigation->GetURL());
  }
  bool passes = false;
  base::Token token, pending;
};

class DocumentNoiseTest : public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();
    ready_ = std::make_unique<ReadyObserver>(web_contents());
  }
  void TearDown() override {
    ready_.reset();
    ChromeRenderViewHostTestHarness::TearDown();
  }
  // The answer before the commit and the one after it have to agree.
  bool Passes(content::RenderFrameHost* frame) {
    EXPECT_EQ(ready_->passes, AlloyNoisePassesWithPage(frame));
    return ready_->passes;
  }
  void Fail(net::Error error) {
    auto failed = NavigationSimulator::CreateBrowserInitiated(site_, web_contents());
    failed->Fail(error);
    failed->CommitErrorPage();
    ASSERT_TRUE(main_rfh()->IsErrorDocument());
  }
  content::RenderFrameHost* Child() {
    return content::RenderFrameHostTester::For(main_rfh())->AppendChild("child");
  }
  // What a request gets while nothing is stored for the site of its top page.
  std::optional<base::Token> Request(content::RenderFrameHost* frame, const GURL& top_url,
                                     bool top_page) {
    return AlloyRequestNoiseIdentity(*profile(), frame, top_url, top_page);
  }
  const GURL site_{"https://alpha.test/page"}, other_{"https://beta.test/page"};
  std::unique_ptr<ReadyObserver> ready_;
};

TEST_F(DocumentNoiseTest, EachSiteOfARedirectHasItsOwnPassingNoiseUntilThePageIsThere) {
  auto moved = NavigationSimulator::CreateBrowserInitiated(site_, web_contents());
  moved->Start();
  const auto first = Request(main_rfh(), site_, true);
  ASSERT_TRUE(first && !first->is_zero());
  EXPECT_EQ(first, Request(main_rfh(), GURL("https://sub.alpha.test/"), true));
  moved->Redirect(other_);
  const auto second = Request(main_rfh(), other_, true);
  ASSERT_TRUE(second && !second->is_zero());
  EXPECT_NE(first, second);
  EXPECT_EQ(first, Request(main_rfh(), site_, true));
  moved->Commit();
  // So what the page gets stored is what its request had.
  EXPECT_EQ(second, ready_->pending);
  // The next navigation knows neither.
  auto next = NavigationSimulator::CreateBrowserInitiated(other_, web_contents());
  next->Start();
  EXPECT_NE(second, Request(main_rfh(), other_, true));
}

TEST_F(DocumentNoiseTest, OnlyAPageThatIsThereHasRequestsOfItsSite) {
  NavigateAndCommit(site_);
  auto* child = NavigationSimulator::NavigateAndCommitFromDocument(other_, Child());
  EXPECT_FALSE(Request(main_rfh(), site_, false));
  EXPECT_FALSE(Request(child, site_, false));
  // Fetched ahead for another site, and a page whose navigation nobody knows.
  EXPECT_TRUE(Request(main_rfh(), other_, false));
  EXPECT_TRUE(Request(nullptr, other_, true));
  // A worker has no frame, but the page that started it was there.
  EXPECT_FALSE(Request(nullptr, site_, false));
  Fail(net::ERR_CONNECTION_REFUSED);
  EXPECT_EQ(content::AlloyDocumentNoiseIdentity(main_rfh()), Request(main_rfh(), site_, false));
}

TEST_F(DocumentNoiseTest, APageHasTheNoiseOfItsSiteUnlessItFailed) {
  NavigateAndCommit(site_);
  EXPECT_FALSE(Passes(main_rfh()));
  for (auto error : {net::ERR_NAME_NOT_RESOLVED, net::ERR_CONNECTION_REFUSED,
                     net::ERR_CERT_AUTHORITY_INVALID, net::ERR_BLOCKED_BY_CLIENT,
                     net::ERR_HTTP_RESPONSE_CODE_FAILURE}) {
    Fail(error);
    EXPECT_TRUE(Passes(main_rfh())) << error;
    // The document keeps what its renderer was told.
    EXPECT_EQ(ready_->token, content::AlloyDocumentNoiseIdentity(main_rfh()));
  }
  NavigateAndCommit(site_);
  EXPECT_FALSE(Passes(main_rfh()));
}

TEST_F(DocumentNoiseTest, AFrameGoesByItsTopPage) {
  NavigateAndCommit(site_);
  auto* child = Child();
  auto failed = NavigationSimulator::CreateRendererInitiated(other_, child);
  failed->Fail(net::ERR_CONNECTION_REFUSED);
  failed->CommitErrorPage();
  child = failed->GetFinalRenderFrameHost();
  ASSERT_TRUE(child->IsErrorDocument());
  EXPECT_FALSE(Passes(child));
  Fail(net::ERR_CONNECTION_REFUSED);
  child = NavigationSimulator::NavigateAndCommitFromDocument(other_, Child());
  EXPECT_FALSE(child->IsErrorDocument());
  EXPECT_TRUE(Passes(child));
  EXPECT_EQ(content::AlloyDocumentNoiseIdentity(main_rfh()),
            content::AlloyDocumentNoiseIdentity(child));
}

TEST_F(DocumentNoiseTest, EveryPageOfAStatelessContextHasPassingNoise) {
  NavigateAndCommit(site_);
  auto* child = Child();
  // Chrome's test profile cannot go through a navigation once it is stateless.
  RequestContextPolicy::AttachStateless(*profile(), NetworkState::kKeep);
  for (auto* frame : {main_rfh(), child}) {
    EXPECT_TRUE(AlloyNoisePassesWithPage(frame));
    content::MockNavigationHandle next(other_, frame);
    EXPECT_TRUE(AlloyNoisePassesWithPage(&next));
  }
  // Nothing outlives such a context, so its requests go the usual way.
  EXPECT_FALSE(Request(main_rfh(), site_, true));
  EXPECT_FALSE(Request(main_rfh(), other_, false));
}
}  // namespace
}  // namespace alloy::site_records
