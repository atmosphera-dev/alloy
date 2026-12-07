// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/integration/native_requests.h"
#include "brave/alloy/guest/integration/integration_client.h"
#include "brave/alloy/guest/stream/view.h"

#include <future>
#include <poll.h>
#include "content/public/test/browser_task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::integration {
namespace {
constexpr Owner kOwner{1, 2, 3, 4};

TEST(GuestNativeRequests, AsyncActionEndsOnceAcrossCompletionSwitchAndClose) {
  content::BrowserTaskEnvironment tasks;
  for (bool finish_first : {false, true}) for (bool close : {false, true})
      for (const std::string native_outcome : {"accepted", "retired"}) {
    auto referee = std::make_shared<ViewReferee>(kOwner.view);
    std::vector<stream::InteractionData> receipts;
    unsigned replies = 0;
    std::function<void(std::string)> finish;
    DeliveryCheck admitted;
    NativeRequests requests(kOwner,
        [&](Owner owner, std::string operation, std::string payload) {
          EXPECT_EQ(kOwner, owner);
          EXPECT_EQ(stream::kInteractionOperation, operation);
          stream::InteractionData action;
          EXPECT_TRUE(stream::UnpackInteraction(payload, &action));
          receipts.push_back(std::move(action));
        }, [](Owner) { return true; }, [] { return 42; }, [] { return 5; },
        [&](Owner, const stream::InteractionData&, auto complete, auto check) {
          finish = std::move(complete); admitted = std::move(check);
        }, referee);
    requests.Call(kOwner, "start", "", [](ProviderResult result, auto) { EXPECT_EQ(ProviderResult::kOk, result); });
    stream::InteractionData action{1, kOwner.document, 5, 0, 7, 0, "app", "edit", {}, "{}"};
    std::string packed;
    ASSERT_TRUE(stream::PackInteraction(action, &packed));
    requests.Call(kOwner, "ui", packed, [&](ProviderResult, auto) { ++replies; });
    ASSERT_TRUE(finish);
    EXPECT_TRUE(admitted());
    if (finish_first) finish(native_outcome);
    if (close) requests.Close();
    else referee->Advance(kOwner, 6);
    EXPECT_FALSE(admitted());
    finish("accepted");
    ASSERT_EQ(1u, receipts.size());
    EXPECT_EQ(finish_first ? native_outcome : "retired", receipts[0].outcome);
    EXPECT_EQ(finish_first && native_outcome != "retired" ? 42u : 0u, receipts[0].dispatch_us);
    EXPECT_EQ(1u, replies);
  }
}

TEST(GuestNativeRequests, ViewCpuObservationFollowsItsSharedRefereeAndGeneration) {
  auto referee = std::make_shared<ViewReferee>(kOwner.view);
  stream::View view(kOwner, 2, 2, [](Owner, auto, auto) {},
      [](Envelope, const auto&) { return true; }, [] { return 42; }, {}, {}, false, {}, {}, referee);
  view.ArmCpu(9);
  EXPECT_FALSE(view.HasCpu(9));
  referee->ArmCpu(kOwner, view.generation(), 9);
  EXPECT_TRUE(referee->CpuPicture(kOwner, view.generation(), 9, 1));
  EXPECT_TRUE(referee->ObserveCpu(kOwner, view.generation(), 9, 1));
  EXPECT_TRUE(view.HasCpu(9));
  view.ArmCpu(9);
  EXPECT_TRUE(view.HasCpu(9));
  EXPECT_TRUE(view.TryGpuPictures());
  EXPECT_FALSE(view.HasCpu(9));
  EXPECT_TRUE(view.UseCpuPictures());
  view.ArmCpu(10);
  referee->ArmCpu(kOwner, view.generation(), 10);
  EXPECT_TRUE(referee->CpuPicture(kOwner, view.generation(), 10, 2));
  EXPECT_TRUE(referee->ObserveCpu(kOwner, view.generation(), 10, 2));
  EXPECT_TRUE(view.HasCpu(10));
  view.Retire();
  EXPECT_FALSE(view.HasCpu(10));
}

class ClipboardHandler final : public AlloyGuestIntegrationHandler {
 public:
  void OnClipboardRequest(CefRefPtr<AlloyGuestClipboardRequest> request) override { received.set_value(request); }
  void OnDownloadProgress(const CefString&, const CefString&, int64_t, int64_t) override {}
  void OnFileSelection(CefRefPtr<AlloyGuestFileSelection>) override {}
  void OnMenuRequest(CefRefPtr<AlloyGuestMenuRequest>) override {}
  void OnDragRequest(CefRefPtr<AlloyGuestDragRequest>) override {}
  void OnFullscreenRequest(CefRefPtr<AlloyGuestFullscreenRequest>) override {}
  void OnFullscreenChanged(uint64_t, uint64_t, bool) override {}
  void OnDragOperationChanged(int, uint64_t) override {}
  void OnRequestEnded(uint64_t, const CefString&) override {}
  void OnUnavailable() override {}
  void OnClosed() override {}
  std::promise<CefRefPtr<AlloyGuestClipboardRequest>> received;
 private:
  IMPLEMENT_REFCOUNTING(ClipboardHandler);
};

TEST(GuestNativeRequests, ClipboardCancellationRevokesQueuedPublicationWithoutAnotherReply) {
  for (bool complete_first : {false, true}) {
    ExtensionEndpoint endpoint;
    std::shared_ptr<ExtensionSink> sink;
    std::shared_ptr<const base::ScopedFD> guard;
    unsigned interactions = 0, cancellations = 0;
    endpoint.attach = [&](Feature, auto attached) { sink = attached; sink->OwnerChanged(kOwner); return true; };
    endpoint.call = [](Feature, auto, auto, auto) { return true; };
    endpoint.owned_call = [&](Feature, Owner, std::string operation, auto, auto reply) {
      if (operation == "cancel-publication") ++cancellations;
      reply(ProviderResult::kOk, 0, {});
      return true;
    };
    endpoint.interact = [&](Feature, Owner, auto, auto) { return ++interactions; };
    endpoint.transient_interact = [&](Feature, Owner, std::string operation, auto, auto revocation) {
      EXPECT_EQ(kGuardedPublicationOperation, operation);
      guard = revocation;
      return ++interactions;
    };
    auto client = MakeClient(std::move(endpoint));
    CefRefPtr<ClipboardHandler> handler = new ClipboardHandler;
    ASSERT_TRUE(client->Start(handler));
    std::string packed;
    ASSERT_TRUE(PackFields({"1", "clipboard-write", R"({"generation":"5","formats":[]})", "0", ""}, &packed));
    sink->Event(kOwner, "request", packed);
    auto request = handler->received.get_future().get();
    ASSERT_TRUE(request);
    if (complete_first) {
      EXPECT_TRUE(request->CompleteWrite("wayland-clipboard", 7));
      ASSERT_TRUE(guard);
      pollfd pipe{guard->get(), POLLIN, 0};
      EXPECT_EQ(0, poll(&pipe, 1, 0));
    }
    request->Deny();
    if (complete_first) {
      pollfd pipe{guard->get(), POLLIN, 0};
      EXPECT_EQ(1, poll(&pipe, 1, 0));
      EXPECT_NE(0, pipe.revents & POLLHUP);
    }
    EXPECT_FALSE(request->CompleteWrite("late", 8));
    EXPECT_EQ(1u, interactions);
    EXPECT_EQ(1u, cancellations);
    sink->Retire();
    sink->Wait();
  }
}
}  // namespace
}  // namespace alloy::guest::integration
