// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <utility>

#include "base/functional/bind.h"
#include "base/memory/raw_ref.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "components/visitedlink/browser/partitioned_visitedlink_writer.h"
#include "components/visitedlink/browser/visitedlink_delegate.h"
#include "components/visitedlink/browser/visitedlink_event_listener.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/test/mock_render_process_host.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace alloy::site_records {
namespace {
// A render process of a page, whose files close right when it is asked for its frames.
class ClosingProcess final : public content::MockRenderProcessHost {
 public:
  ClosingProcess(content::RenderFrameHost& frame, base::OnceClosure close)
      : MockRenderProcessHost(frame.GetBrowserContext()), frame_(frame), close_(std::move(close)) {}
  void ForEachRenderFrameHost(base::FunctionRef<void(content::RenderFrameHost*)> on_frame) override {
    if (close_) std::move(close_).Run();
    on_frame(&*frame_);
  }
  bool asked() const { return !close_; }
 private:
  const raw_ref<content::RenderFrameHost> frame_;
  base::OnceClosure close_;
};
class HeldBuild final : public visitedlink::VisitedLinkDelegate {
 public:
  void RebuildTable(const scoped_refptr<URLEnumerator>&) override {}
  void BuildVisitedLinkTable(const scoped_refptr<VisitedLinkEnumerator>& links) override { links_ = links; }
  void Finish() { std::exchange(links_, nullptr)->OnVisitedLinkComplete(true); }
 private:
  scoped_refptr<VisitedLinkEnumerator> links_;
};

class VisitedLinkSalts : public ChromeRenderViewHostTestHarness {};
TEST_F(VisitedLinkSalts, AreLeftOutWhenFilesCloseMeanwhile) {
  RecordCapabilityIssuer profile(base::UnguessableToken::Create(), base::UnguessableToken::Create(),
                                 base::UnguessableToken::Create(), StorageMode::kEncrypted);
  RequestContextPolicy::AttachEncrypted(*browser_context(), profile.Issue(StorePurpose::kProfileSettings));
  NavigateAndCommit(GURL("https://example.test/page"));
  HeldBuild delegate;
  visitedlink::PartitionedVisitedLinkWriter writer(browser_context(), &delegate);
  ASSERT_TRUE(writer.Init());
  ClosingProcess process(*main_rfh(), base::BindOnce(&RecordCapabilityIssuer::Revoke, base::Unretained(&profile)));
  static_cast<visitedlink::VisitedLinkEventListener*>(writer.GetListener())->OnRenderProcessHostCreated(&process);
  delegate.Finish();
  task_environment()->RunUntilIdle();
  EXPECT_TRUE(process.asked());
  EXPECT_FALSE(writer.GetOrAddOriginSalt(main_rfh()->GetLastCommittedOrigin()));
}
}  // namespace
}  // namespace alloy::site_records
