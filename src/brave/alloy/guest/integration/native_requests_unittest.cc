// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/integration/native_requests.h"
#include "brave/alloy/guest/integration/integration_client.h"
#include "brave/alloy/guest/stream/view.h"

#include <future>
#include <poll.h>
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "content/public/test/browser_task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "ui/base/clipboard/clipboard_monitor.h"
#include "ui/base/clipboard/clipboard_observer.h"

namespace alloy::guest::integration {
namespace {
constexpr Owner kOwner{1, 2, 3, 4};

struct ClipboardNews final : ui::ClipboardObserver {
  ClipboardNews() { ui::ClipboardMonitor::GetInstance()->AddObserver(this); }
  ~ClipboardNews() override { ui::ClipboardMonitor::GetInstance()->RemoveObserver(this); }
  void OnClipboardDataChanged() override { ++count; }
  int count = 0;
};

// A changed clipboard is news for the view, so a document that is still loading
// must not swallow it. The same call for a document's content is still refused.
TEST(GuestNativeRequests, ClipboardChangeIsHeardWhileADocumentLoads) {
  content::BrowserTaskEnvironment tasks;
  ClipboardNews news;
  bool document_ready = true;
  NativeRequests requests(kOwner, [](Owner, auto, auto) {},
      [&](Owner) { return document_ready; }, [] { return 42; }, [] { return 5; }, {},
      std::make_shared<ViewReferee>(kOwner.view));
  std::vector<ProviderResult> results;
  const auto call = [&](const std::string& operation, const std::string& payload = {}) {
    requests.Call(kOwner, operation, payload,
                  [&](ProviderResult result, auto) { results.push_back(result); });
  };
  call("clipboard-changed");  // Nobody has started the endpoint.
  EXPECT_EQ(0, news.count);
  call("start");
  document_ready = false;
  call("clipboard-changed");
  EXPECT_EQ(1, news.count);
  call("cancel-publication", "1");
  EXPECT_EQ((std::vector{ProviderResult::kUnavailable, ProviderResult::kOk,
                         ProviderResult::kOk, ProviderResult::kCancelled}), results);
}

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
    if (finish_first) {
      if (native_outcome == "accepted") EXPECT_TRUE(admitted());
      finish(native_outcome);
    }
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

TEST(GuestNativeRequests, BufferedAsyncActionKeepsFirstTerminalResult) {
  content::BrowserTaskEnvironment tasks;
  auto referee = std::make_shared<ViewReferee>(kOwner.view);
  std::vector<stream::InteractionData> receipts;
  std::vector<std::function<void(std::string)>> finish;
  uint64_t now = 42;
  unsigned replies = 0;
  NativeRequests requests(kOwner,
      [&](Owner, std::string operation, std::string payload) {
        EXPECT_EQ(stream::kInteractionOperation, operation);
        stream::InteractionData action;
        ASSERT_TRUE(stream::UnpackInteraction(payload, &action));
        receipts.push_back(std::move(action));
      }, [](Owner) { return true; }, [&] { return now; }, [] { return 5; },
      [&](Owner, const stream::InteractionData&, auto complete, auto) {
        finish.push_back(std::move(complete));
      }, referee);
  requests.Call(kOwner, "start", "", [](ProviderResult result, auto) { EXPECT_EQ(ProviderResult::kOk, result); });
  for (uint64_t id : {1, 2}) {
    stream::InteractionData action{id, kOwner.document, 5, 0, 7, 0, "app", "edit", {}, "{}"};
    std::string packed;
    ASSERT_TRUE(stream::PackInteraction(action, &packed));
    requests.Call(kOwner, "ui", packed, [&](ProviderResult result, auto) {
      EXPECT_EQ(ProviderResult::kOk, result);
      ++replies;
    });
  }
  ASSERT_EQ(2u, finish.size());
  finish[1]("accepted");
  EXPECT_TRUE(receipts.empty());
  ++now;
  finish[1]("rejected:invalid");
  EXPECT_TRUE(receipts.empty());
  finish[0]("accepted");
  ASSERT_EQ(2u, receipts.size());
  EXPECT_EQ(2u, replies);
  EXPECT_EQ(2u, receipts[1].id);
  EXPECT_EQ("accepted", receipts[1].outcome);
  EXPECT_EQ(42u, receipts[1].dispatch_us);
}

TEST(GuestNativeRequests, UiActionRechecksViewGuardAcrossAsyncDispatch) {
  content::BrowserTaskEnvironment tasks;
  for (bool native_first : {false, true}) {
    auto referee = std::make_shared<ViewReferee>(kOwner.view);
    bool live = true;
    bool dispatched = false;
    std::vector<std::string> delivery;
    std::function<void()> dispatch;
    NativeRequests requests(kOwner,
        [&](Owner, auto, std::string payload) {
          stream::InteractionData receipt;
          ASSERT_TRUE(stream::UnpackInteraction(payload, &receipt));
          delivery.push_back(receipt.outcome);
        }, [](Owner) { return true; }, [] { return 42; }, [] { return 5; },
        [&](Owner, const stream::InteractionData&, auto complete, auto admitted) {
          dispatch = [&, complete = std::move(complete), admitted = std::move(admitted)] {
            dispatched = admitted();
            if (dispatched) {
              live = false;  // Revocation during the native effect cannot undo its claim.
              requests.Close();
              referee->BeginClose();
              referee->Boundary([&] { delivery.push_back("closed"); });
              EXPECT_TRUE(delivery.empty());
            }
            complete(dispatched ? "accepted" : "rejected:invalid");
          };
        }, referee);
    requests.Call(kOwner, "start", "", [](ProviderResult result, auto) { EXPECT_EQ(ProviderResult::kOk, result); });
    stream::InteractionData action{1, kOwner.document, 5, 0, 7, 0, "app", "edit", {}, "{}"};
    std::string packed;
    ASSERT_TRUE(stream::PackInteraction(action, &packed));
    requests.Call(kOwner, "ui", packed, [&](ProviderResult, auto) { delivery.push_back("reply"); },
                  [&] { return live; });
    ASSERT_TRUE(dispatch);
    if (native_first) dispatch();
    live = false;
    if (!native_first) dispatch();
    requests.Close();
    EXPECT_EQ(native_first, dispatched);
    if (native_first) EXPECT_EQ((std::vector<std::string>{"accepted", "reply", "closed"}), delivery);
    else EXPECT_EQ((std::vector<std::string>{"retired", "reply"}), delivery);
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

// The document-not-ready path must not dispatch to a CEF host at all.
class UnreadyBrowser final : public CefBrowser {
 public:
  bool IsValid() override { return true; }
  CefRefPtr<CefBrowserHost> GetHost() override { ADD_FAILURE() << "Unexpected native dispatch"; return {}; }
  bool CanGoBack() override { return false; }
  void GoBack() override {}
  bool CanGoForward() override { return false; }
  void GoForward() override {}
  bool IsLoading() override { return true; }
  void Reload() override {}
  void ReloadIgnoreCache() override {}
  void StopLoad() override {}
  int GetIdentifier() override { return 1; }
  bool IsSame(CefRefPtr<CefBrowser> that) override { return that.get() == this; }
  bool IsPopup() override { return false; }
  bool HasDocument() override { return false; }
  CefRefPtr<CefFrame> GetMainFrame() override { return {}; }
  CefRefPtr<CefFrame> GetFocusedFrame() override { return {}; }
  CefRefPtr<CefFrame> GetFrameByIdentifier(const CefString&) override { return {}; }
  CefRefPtr<CefFrame> GetFrameByName(const CefString&) override { return {}; }
  size_t GetFrameCount() override { return 0; }
  void GetFrameIdentifiers(std::vector<CefString>&) override {}
  void GetFrameNames(std::vector<CefString>&) override {}
 private:
  IMPLEMENT_REFCOUNTING(UnreadyBrowser);
};

TEST(GuestNativeRequests, NotReadyInputDrainsBehindEarlierActionBeforeClose) {
  content::BrowserTaskEnvironment tasks;
  auto referee = std::make_shared<ViewReferee>(kOwner.view);
  std::vector<std::string> delivery;
  auto event = [&](Owner owner, std::string operation, std::string payload) {
    ASSERT_EQ(kOwner, owner);
    ASSERT_EQ(stream::kInteractionOperation, operation);
    stream::InteractionData receipt;
    ASSERT_TRUE(stream::UnpackInteraction(payload, &receipt));
    delivery.push_back(std::to_string(receipt.id) + ':' + receipt.outcome);
  };
  // Starting with an unavailable copier keeps the setup off the CEF host.
  stream::View view(kOwner, 2, 2, event, [](Envelope, const auto&) { return true; },
      [] { return 42; }, {}, "/dev/null", true, {}, {}, referee);
  view.Bind(new UnreadyBrowser);
  std::function<void(std::string)> finish;
  NativeRequests requests(kOwner, event, [](Owner) { return true; }, [] { return 42; },
      [&] { return view.generation(); },
      [&](Owner, const stream::InteractionData&, auto complete, auto) { finish = std::move(complete); }, referee);
  auto ok = [](ProviderResult result, auto) { EXPECT_EQ(ProviderResult::kOk, result); };
  std::string packed;
  ASSERT_TRUE(PackFields({"2", "65536"}, &packed));
  view.Call(kOwner, "start", packed, false, ok);
  requests.Call(kOwner, "start", "", ok);
  stream::InteractionData action{1, kOwner.document, view.generation(), 0, 7, 0, "app", "edit", {}, "{}"};
  ASSERT_TRUE(stream::PackInteraction(action, &packed));
  requests.Call(kOwner, "ui", packed, [](ProviderResult, auto) {});
  ASSERT_TRUE(finish);
  stream::InteractionData input{2, kOwner.document, view.generation(), 0, 7, 0, "app", "key", {}, "{}"};
  ASSERT_TRUE(stream::PackInteraction(input, &packed));
  view.Call(kOwner, "input", packed, false, [&](ProviderResult result, auto payload) {
    ok(result, payload);
    delivery.push_back("2:reply");
  });
  EXPECT_TRUE(delivery.empty());
  view.Retire();
  referee->Boundary([&] { delivery.push_back("closed"); });
  finish("accepted");
  EXPECT_EQ((std::vector<std::string>{"1:retired", "2:rejected:document-not-ready", "2:reply", "closed"}), delivery);
}

TEST(GuestNativeRequests, CloseRetiresActionsBeforeDeliveringFirstReceipt) {
  content::BrowserTaskEnvironment tasks;
  auto referee = std::make_shared<ViewReferee>(kOwner.view);
  std::vector<DeliveryCheck> admit;
  std::vector<std::function<void(std::string)>> finish;
  std::vector<std::string> outcomes;
  NativeRequests requests(kOwner,
      [&](Owner, std::string operation, std::string payload) {
        ASSERT_EQ(stream::kInteractionOperation, operation);
        stream::InteractionData action;
        ASSERT_TRUE(stream::UnpackInteraction(payload, &action));
        outcomes.push_back(action.outcome);
        if (action.id == 1 && admit[1]()) finish[1]("accepted");
      }, [](Owner) { return true; }, [] { return 42; }, [] { return 5; },
      [&](Owner, const stream::InteractionData&, auto complete, auto check) {
        admit.push_back(std::move(check)); finish.push_back(std::move(complete));
      }, referee);
  requests.Call(kOwner, "start", {}, [](ProviderResult result, auto) { EXPECT_EQ(ProviderResult::kOk, result); });
  for (uint64_t id : {1, 2}) {
    stream::InteractionData action{id, kOwner.document, 5, 0, 7, 0, "app", "edit", {}, "{}"};
    std::string packed;
    ASSERT_TRUE(stream::PackInteraction(action, &packed));
    requests.Call(kOwner, "ui", packed, [](ProviderResult, auto) {});
  }
  ASSERT_EQ(2u, admit.size());
  requests.Close();
  EXPECT_EQ((std::vector<std::string>{"retired", "retired"}), outcomes);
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

CefRefPtr<AlloyGuestClipboardRequest> WaitForClipboardRequest(
    ClipboardHandler& handler, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  auto received = handler.received.get_future();
  if (received.wait_for(timeout) != std::future_status::ready) return nullptr;
  return received.get();
}

void RetireClipboardWorker(const std::shared_ptr<ExtensionSink>& sink) {
  if (!sink) return;
  sink->Retire();
  sink->Wait();
}

TEST(GuestNativeRequests, MissingClipboardRequestReturnsWithoutAValue) {
  CefRefPtr<ClipboardHandler> handler = new ClipboardHandler;
  EXPECT_FALSE(WaitForClipboardRequest(*handler, std::chrono::milliseconds(0)));
}

TEST(GuestNativeRequests, EndedClipboardRequestReleasesItsPublicationReader) {
  ExtensionEndpoint endpoint;
  std::shared_ptr<ExtensionSink> sink;
  std::shared_ptr<const base::ScopedFD> transport_guard;
  endpoint.attach = [&](Feature, auto attached) { sink = attached; sink->OwnerChanged(kOwner); return true; };
  endpoint.call = [](Feature, auto, auto, auto) { return true; };
  endpoint.owned_call = [](Feature, Owner, auto, auto, auto reply) {
    reply(ProviderResult::kOk, 0, {});
    return true;
  };
  endpoint.transient_interact = [&](Feature, Owner, auto, auto, auto revocation) {
    transport_guard = std::move(revocation);
    return 1;
  };
  auto client = MakeClient(std::move(endpoint));
  CefRefPtr<ClipboardHandler> handler = new ClipboardHandler;
  base::ScopedClosureRunner retire(base::BindOnce(&RetireClipboardWorker, std::cref(sink)));
  ASSERT_TRUE(client->Start(handler));
  std::string packed;
  EXPECT_TRUE(PackFields({"1", "clipboard-write", R"({"generation":"5","formats":[]})", "0", ""}, &packed));
  sink->Event(kOwner, "request", packed);
  auto request = WaitForClipboardRequest(*handler);
  if (request) EXPECT_TRUE(request->CompleteWrite("wayland-clipboard", 7));
  retire.RunAndReset();
  ASSERT_TRUE(request);
  ASSERT_TRUE(transport_guard);
  pollfd pipe{transport_guard->get(), POLLIN, 0};
  EXPECT_EQ(1, poll(&pipe, 1, 0));
  EXPECT_NE(0, pipe.revents & POLLHUP);
  std::weak_ptr<const base::ScopedFD> reader = transport_guard;
  transport_guard.reset();
  EXPECT_TRUE(reader.expired());
  EXPECT_FALSE(request->CompleteWrite("late", 8));
}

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
    base::ScopedClosureRunner retire(base::BindOnce(&RetireClipboardWorker, std::cref(sink)));
    ASSERT_TRUE(client->Start(handler));
    std::string packed;
    ASSERT_TRUE(PackFields({"1", "clipboard-write", R"({"generation":"5","formats":[]})", "0", ""}, &packed));
    sink->Event(kOwner, "request", packed);
    auto request = WaitForClipboardRequest(*handler);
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
  }
}
}  // namespace
}  // namespace alloy::guest::integration
