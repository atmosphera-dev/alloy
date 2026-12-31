// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// What a page tells of its accessibility tree while its load hangs.
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/time/time.h"
#include "net/base/net_errors.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/platform/web_navigation_body_loader.h"
#include "third_party/blink/public/platform/web_url_error.h"
#include "third_party/blink/renderer/core/accessibility/ax_context.h"
#include "third_party/blink/renderer/core/dom/document.h"
#include "third_party/blink/renderer/core/dom/element.h"
#include "third_party/blink/renderer/core/frame/frame_test_helpers.h"
#include "third_party/blink/renderer/core/frame/local_frame.h"
#include "third_party/blink/renderer/core/html_names.h"
#include "third_party/blink/renderer/core/loader/document_loader.h"
#include "third_party/blink/renderer/core/loader/frame_loader.h"
#include "third_party/blink/renderer/core/testing/sim/sim_request.h"
#include "third_party/blink/renderer/core/testing/sim/sim_test.h"
#include "third_party/blink/renderer/modules/accessibility/ax_object_cache_impl.h"
#include "ui/accessibility/ax_tree_id.h"
#include "ui/accessibility/ax_tree_update.h"

namespace blink {
namespace {

// Keeps what the browser would get.
class Browser final : public frame_test_helpers::TestWebFrameClient {
 public:
  bool IsAccessibilityEnabled() const override { return true; }
  bool SendAccessibilitySerialization(std::vector<ui::AXTreeUpdate> updates,
                                      std::vector<ui::AXEvent>,
                                      ui::AXLocationAndScrollUpdates,
                                      bool) override {
    if (refuses_) {
      return false;
    }
    ++sent_;
    waits_for_answer_ = true;
    for (const auto& update : updates) {
      if (update.has_tree_data) {
        loaded_ = update.tree_data.loaded;
      }
      for (const auto& node : update.nodes) {
        names_.push_back(
            node.GetStringAttribute(ax::mojom::StringAttribute::kName));
      }
    }
    return true;
  }
  bool Has(const std::string& name) const {
    return std::ranges::find(names_, name) != names_.end();
  }

  int sent_ = 0;
  bool loaded_ = false, refuses_ = false, waits_for_answer_ = false;
  std::vector<std::string> names_;
};

class AlloyLoadingPageTest : public SimTest {
 protected:
  AlloyLoadingPageTest()
      : SimTest(base::test::TaskEnvironment::TimeSource::MOCK_TIME) {}
  std::unique_ptr<frame_test_helpers::TestWebFrameClient>
  CreateWebFrameClientForMainFrame() override {
    return std::make_unique<Browser>();
  }
  void TearDown() override {
    context_.reset();
    if (picture_) {
      picture_->Complete();
    }
    if (page_ && !stopped_) {
      page_->Finish();
    }
    SimTest::TearDown();
  }

  // The picture never arrives, or the rest of the page does not. The page ends
  // with white space: after that Chromium waits for more content.
  void Show(bool half) {
    page_.emplace("https://example.com/", "text/html");
    if (!half) {
      picture_.emplace("https://example.com/picture", "image/png");
    }
    LoadURL("https://example.com/");
    // The tree is wanted before the page comes, so it knows the white space.
    GetDocument().GetFrame()->SetEmbeddingToken(
        ui::AXTreeID::CreateNewAXTreeID().token().value());
    context_ = std::make_unique<AXContext>(GetDocument(),
                                           ui::kAXModeDefaultForTests);
    const char* content =
        "<p id=first>One</p><p id=second>Two</p><button id=button>Go</button>";
    if (half) {
      page_->Write(String(content) + "\n");
    } else {
      page_->Complete(String(content) + "<img src=/picture>\n");
      page_.reset();
    }
    Cache().DescribeAgain();
    Pass(base::Seconds(3));
    ASSERT_FALSE(GetDocument().IsLoadCompleted());
    ASSERT_TRUE(App().Has("Go"));
    ASSERT_FALSE(App().loaded_);
    Forget();
  }
  AXObjectCacheImpl& Cache() {
    return *To<AXObjectCacheImpl>(GetDocument().ExistingAXObjectCache());
  }
  Browser& App() { return static_cast<Browser&>(WebFrameClient()); }
  void Forget() {
    App().names_.clear();
    App().sent_ = drawn_ = 0;
  }
  void Say(const char* id, const char* text) {
    GetElementById(id)->setTextContent(text);
  }
  void Answer() {
    if (std::exchange(App().waits_for_answer_, false)) {
      Cache().OnSerializationReceived();
    }
  }
  // Time goes by. The page is drawn whenever it wants to be.
  void Pass(base::TimeDelta time, bool answers = true) {
    for (base::TimeDelta step = base::Milliseconds(10); time.is_positive();
         time -= step) {
      task_environment().FastForwardBy(step);
      if (Compositor().NeedsBeginFrame()) {
        ++drawn_;
        Compositor().BeginFrame();
      }
      if (answers) {
        Answer();
      }
    }
  }
  // An update comes, so the next change has to wait for its time.
  void Update() {
    Say("first", "Early");
    Pass(base::Milliseconds(100));
    ASSERT_TRUE(App().Has("Early"));
    ASSERT_EQ(1, App().sent_);
    Forget();
  }

  std::optional<SimRequest> page_;
  std::optional<SimSubresourceRequest> picture_;
  std::unique_ptr<AXContext> context_;
  int drawn_ = 0;
  bool stopped_ = false;
};

TEST_F(AlloyLoadingPageTest, AChangeSoonAfterAnUpdateIsSent) {
  Show(false);
  Update();
  Say("second", "Later");
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().Has("Later"));
  EXPECT_EQ(1, App().sent_);
}

TEST_F(AlloyLoadingPageTest, SeveralChangesThatWaitAreSentTogether) {
  Show(false);
  Update();
  Say("second", "Sooner");
  Pass(base::Milliseconds(50));
  Say("second", "Later");
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().Has("Later"));
  EXPECT_FALSE(App().Has("Sooner"));
  EXPECT_EQ(1, App().sent_);
}

TEST_F(AlloyLoadingPageTest, AChangeThatDrawsNothingIsSent) {
  Show(false);
  GetElementById("button")->setAttribute(html_names::kAriaLabelAttr,
                                         AtomicString("Later"));
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().Has("Later"));
}

TEST_F(AlloyLoadingPageTest, AChangeBeforeTheBrowserHasAnsweredIsSent) {
  Show(false);
  Say("first", "Early");
  Pass(base::Milliseconds(100), false);
  ASSERT_TRUE(App().Has("Early"));
  Say("second", "Later");
  Pass(base::Seconds(1), false);
  EXPECT_FALSE(App().Has("Later"));
  Answer();
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().Has("Later"));
}

TEST_F(AlloyLoadingPageTest, AChangeIsSentThoughTheRestOfThePageDoesNotCome) {
  Show(true);
  // Not a new text: outside of a script it would count as more of the page.
  GetElementById("button")->setAttribute(html_names::kAriaLabelAttr,
                                         AtomicString("Later"));
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().Has("Later"));
}

TEST_F(AlloyLoadingPageTest, AStillPageIsNotDrawn) {
  Show(false);
  Update();
  Pass(base::Seconds(10));
  EXPECT_EQ(0, App().sent_);
  EXPECT_EQ(0, drawn_);
}

TEST_F(AlloyLoadingPageTest, ABusyPageWaitsBetweenItsUpdates) {
  Show(false);
  Update();
  for (int i = 0; i < 500; ++i) {
    GetElementById("button")->setAttribute(html_names::kAriaLabelAttr,
                                           AtomicString::Number(i));
    Pass(base::Milliseconds(10));
  }
  EXPECT_GE(App().sent_, 5);
  EXPECT_LE(App().sent_, 5000 / 350 + 1);
  // These changes draw nothing, so only the updates do.
  EXPECT_LE(drawn_, 2 * (5000 / 350 + 1));
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().Has("499"));
}

TEST_F(AlloyLoadingPageTest, AnUpdateThatCannotBeSentIsNoEndlessTask) {
  Show(false);
  App().refuses_ = true;
  Say("first", "Early");
  Pass(base::Seconds(5));
  EXPECT_LE(drawn_, 3);
  App().refuses_ = false;
  Say("second", "Later");
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().Has("Later"));
}

// Half of a page, and then nothing more comes.
TEST_F(AlloyLoadingPageTest, AStoppedPageSaysThatItsLoadHasEnded) {
  Show(true);
  stopped_ = true;
  GetDocument().GetFrame()->Loader().StopAllLoaders(/*abort_client=*/true);
  ASSERT_TRUE(GetDocument().IsLoadCompleted());
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().loaded_);
  EXPECT_EQ(1, App().sent_);
}

TEST_F(AlloyLoadingPageTest, APageWhoseConnectionBreaksSaysThatItsLoadHasEnded) {
  Show(true);
  stopped_ = true;
  static_cast<WebNavigationBodyLoader::Client*>(GetDocument().Loader())
      ->BodyLoadingFinished(
          base::TimeTicks::Now(), 0, 0, 0,
          WebURLError(net::ERR_CONTENT_LENGTH_MISMATCH, GetDocument().Url()));
  ASSERT_FALSE(GetDocument().IsLoadCompleted());
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().loaded_);
  EXPECT_EQ(1, App().sent_);
  // The page is still there and can change. It waits no longer than any other
  // page whose load has ended.
  Forget();
  for (int i = 0; i < 300; ++i) {
    Say("second", i < 299 ? "Sooner" : "Later");
    GetElementById("button")->setAttribute(html_names::kAriaLabelAttr,
                                           AtomicString::Number(i));
    Pass(base::Milliseconds(10));
  }
  EXPECT_GT(App().sent_, 3000 / 350 + 1);
  EXPECT_LE(App().sent_, 3000 / 150 + 1);
  Pass(base::Seconds(1));
  EXPECT_TRUE(App().Has("Later"));
}

TEST_F(AlloyLoadingPageTest, APageThatIsWrittenAnewIsLoadingAgain) {
  Show(true);
  stopped_ = true;
  GetDocument().GetFrame()->Loader().StopAllLoaders(/*abort_client=*/true);
  EXPECT_TRUE(AXObjectCacheImpl::HasLoadEnded(GetDocument()));
  GetDocument().OpenForNavigation(kForceSynchronousParsing,
                                  AtomicString("text/html"),
                                  AtomicString("UTF-8"));
  EXPECT_FALSE(AXObjectCacheImpl::HasLoadEnded(GetDocument()));
  GetDocument().CancelParsing();
}

}  // namespace
}  // namespace blink
