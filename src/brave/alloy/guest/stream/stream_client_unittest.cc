// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/stream_client.h"

#include <chrono>
#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

#include "brave/alloy/guest/media/gpu_lease.h"
#include "brave/alloy/guest/media/gpu_pool.h"
#include "brave/alloy/guest/stream/callback_queue.h"
#include "brave/alloy/guest/stream/lease.h"
#include "brave/alloy/guest/stream/input.h"
#include "brave/alloy/guest/session/view_referee.h"
#include "include/cef_api_hash.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::stream {
namespace {
constexpr Owner kOwner{1, 2, 3, 4};

class ScopedCallbackRelease {
 public:
  explicit ScopedCallbackRelease(std::promise<void>& gate) : gate_(&gate) {}
  ~ScopedCallbackRelease() { Release(); }
  ScopedCallbackRelease(const ScopedCallbackRelease&) = delete;
  ScopedCallbackRelease& operator=(const ScopedCallbackRelease&) = delete;

  void Release() {
    if (auto* gate = std::exchange(gate_, nullptr)) gate->set_value();
  }

 private:
  std::promise<void>* gate_;
};

class Handler final : public AlloyGuestStreamHandler {
 public:
  // Install before Start, and keep the release guard inside the fixture's
  // scope so an early return opens the gate before the fixture joins the lane.
  [[nodiscard]] ScopedCallbackRelease GateConfiguration() {
    unblock_ = release_configuration_.get_future();
    return ScopedCallbackRelease(release_configuration_);
  }

  std::future<void> WatchNextPopup() {
    return popup_.emplace().get_future();
  }

  void OnConfigured(uint64_t generation, int, int, double) override {
    events.push_back("configured:" + std::to_string(generation));
    if (generation == 5 && unblock_.valid()) {
      entered.set_value();
      unblock_.wait();
    }
    if (generation == 6) advanced.set_value();
  }
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    events.push_back("frame:" + std::to_string(frame->GetSequence()));
    if (on_frame) on_frame(frame->GetSequence());
    if (!first_picture_) {
      first_picture_ = true;
      picture.set_value(std::move(frame));
    }
  }
  void OnPopup(bool, const CefRect&, uint64_t generation) override {
    if (record_state) events.push_back("popup:" + std::to_string(generation));
    if (!popup_) return;
    popup_->set_value();
    popup_.reset();
  }
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup>, const CefString&, const CefString&,
                    int, bool, const CefRect&) override {}
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnInteraction(CefRefPtr<AlloyGuestInteraction>) override {}
  void OnCursor(int type, CefRefPtr<CefBinaryValue> pixels, int width, int height,
                int hx, int hy, double scale, uint64_t generation) override {
    if (!record_state) return;
    events.push_back("cursor:" + std::to_string(generation));
    std::string bytes(pixels ? pixels->GetSize() : 0, '\0');
    if (pixels) EXPECT_EQ(bytes.size(), pixels->GetData(bytes.data(), bytes.size(), 0));
    cursors.push_back({type, width, height, hx, hy, scale, std::move(bytes)});
    if (on_cursor) on_cursor();
  }
  void OnImeBounds(const CefRange& selection, const std::vector<CefRect>& bounds,
                   uint64_t generation) override {
    if (!record_state) return;
    events.push_back("ime:" + std::to_string(generation));
    ime.push_back({selection, bounds});
  }
  void OnPresentationTiming(uint64_t epoch, bool, uint64_t, uint64_t, uint64_t) override {
    events.push_back("timing:" + std::to_string(epoch));
    last_epoch = epoch;
    ++receipts;
  }
  void OnUnavailable() override { unavailable.set_value(); }
  void OnClosed() override { events.push_back("closed"); }

  std::promise<void> entered, advanced;
  std::promise<void> unavailable;
  std::promise<CefRefPtr<AlloyGuestFrame>> picture;
  uint64_t last_epoch = 0;
  unsigned receipts = 0;
  std::vector<std::string> events;
  std::function<void(uint64_t)> on_frame;
  bool record_state = false;
  struct CursorValue {
    int type, width, height, hx, hy;
    double scale;
    std::string pixels;
  };
  struct ImeValue { CefRange selection; std::vector<CefRect> bounds; };
  std::vector<CursorValue> cursors;
  std::vector<ImeValue> ime;
  std::function<void()> on_cursor;

 private:
  bool first_picture_ = false;
  std::promise<void> release_configuration_;
  std::future<void> unblock_;
  std::optional<std::promise<void>> popup_;
  IMPLEMENT_REFCOUNTING(Handler);
};

struct StreamFixture {
  explicit StreamFixture(GpuFrameImport import = media::ImportGpuFrame,
                         media::FenceProbe probe = media::ProbeSyncFile) {
    ExtensionEndpoint endpoint;
    endpoint.attach = [this](Feature feature, std::shared_ptr<ExtensionSink> attached) {
      EXPECT_EQ(Feature::kStream, feature);
      sink = std::move(attached);
      if (publish) publish();
      sink->OwnerChanged(kOwner);
      return true;
    };
    endpoint.call = [this](Feature feature, std::string operation, std::string payload, ExtensionCompletion reply) {
      return call ? call(feature, std::move(operation), std::move(payload), std::move(reply)) : true;
    };
    endpoint.referee = [this] { return referee; };
    endpoint.owned_call = [this](Feature feature, Owner owner, std::string operation,
        std::string payload, ExtensionCompletion completion) {
      return owned_call && owned_call(feature, owner, std::move(operation),
                                     std::move(payload), std::move(completion));
    };
    endpoint.release = [this](Feature feature, Owner owner, std::string payload) {
      if (release) return release(feature, owner, std::move(payload));
      return true;
    };
    stream = MakeClient(std::move(endpoint), {}, import, std::move(probe));
  }
  ~StreamFixture() { if (sink) { sink->Retire(); sink->Wait(); } }

  void Event(std::string operation, std::vector<std::string> fields, Owner owner = kOwner) {
    std::string payload;
    ASSERT_TRUE(PackFields(fields, &payload));
    sink->Event(owner, std::move(operation), std::move(payload));
  }

  void StateEvents(Owner owner, uint64_t generation, int value) {
    // Custom cursors create real CEF values, which need the API version set.
    ASSERT_NE(nullptr, cef_api_hash(CEF_API_VERSION, 0));
    const auto gen = std::to_string(generation), coordinate = std::to_string(value);
    Event("cursor", {gen, std::to_string(CT_CUSTOM), "2", "2", "1", "0", "2",
                     std::string(16, static_cast<char>(value))}, owner);
    Event("ime-bounds", {gen, "{\"selection\":[1,2],\"bounds\":[[" + coordinate +
          ",3,4,5],[6,7,0,8]]}"}, owner);
  }
  void PopupEvent(Owner owner, uint64_t generation) {
    Event("popup", {std::to_string(generation), "1", "1", "2", "3", "4", "DIP"}, owner);
  }

  std::shared_ptr<ExtensionSink> sink;
  CefRefPtr<AlloyGuestStream> stream;
  decltype(ExtensionEndpoint::release) release;
  ExtensionCall call;
  decltype(ExtensionEndpoint::owned_call) owned_call;
  std::shared_ptr<ViewReferee> referee = std::make_shared<ViewReferee>(kOwner.view);
  std::function<void()> publish;
};

TEST(GuestCallbackQueue, LatestValueReplacesAndReleasesPendingOne) {
  for (auto kind : {CallbackStateKind::kCursor, CallbackStateKind::kImeBounds}) {
    std::deque<CallbackTask> queue;
    std::weak_ptr<int> previous;
    int delivered = 0;
    for (int value = 1; value <= 1000; ++value) {
      auto payload = std::make_shared<int>(value);
      QueueLatest(queue, kind, [payload, &delivered] { delivered = *payload; });
      EXPECT_TRUE(previous.expired());
      previous = payload;
      ASSERT_EQ(1u, queue.size());
    }
    queue.front()();
    EXPECT_EQ(1000, delivered);
  }
}

TEST(GuestCallbackQueue, LatestValueKeepsOtherWorkAndTakesItsOwnPosition) {
  std::deque<CallbackTask> queue;
  std::vector<std::string> events;
  QueueLatest(queue, CallbackStateKind::kCursor, [&] { events.push_back("old-cursor"); });
  queue.push_back([&] { events.push_back("ordinary"); });
  queue.push_back([&] { events.push_back("terminal"); });
  queue.back().terminal = true;
  QueueLatest(queue, CallbackStateKind::kImeBounds, [&] { events.push_back("ime"); });
  QueueLatest(queue, CallbackStateKind::kCursor, [&] { events.push_back("cursor"); });
  for (auto& task : queue) task();
  EXPECT_EQ((std::vector<std::string>{"ordinary", "terminal", "ime", "cursor"}), events);
}

void ExpectState(const Handler& handler, size_t index, int value) {
  ASSERT_LT(index, handler.cursors.size());
  const auto& cursor = handler.cursors[index];
  EXPECT_EQ(CT_CUSTOM, cursor.type);
  EXPECT_EQ(2, cursor.width);
  EXPECT_EQ(2, cursor.height);
  EXPECT_EQ(1, cursor.hx);
  EXPECT_EQ(0, cursor.hy);
  EXPECT_EQ(2, cursor.scale);
  EXPECT_EQ(std::string(16, static_cast<char>(value)), cursor.pixels);
  ASSERT_LT(index, handler.ime.size());
  const auto& ime = handler.ime[index];
  EXPECT_EQ(1u, ime.selection.from);
  EXPECT_EQ(2u, ime.selection.to);
  ASSERT_EQ(2u, ime.bounds.size());
  EXPECT_EQ(CefRect(value, 3, 4, 5), ime.bounds[0]);
  EXPECT_EQ(CefRect(6, 7, 0, 8), ime.bounds[1]);
}

TEST(GuestStreamClient, StalledHandlerReceivesOnlyTheLatestCursorAndImeBounds) {
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  handler->record_state = true;
  auto release = handler->GateConfiguration();
  auto entered = handler->entered.get_future();
  auto popup = handler->WatchNextPopup();
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"5", "10", "10", "1"});
  ASSERT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
  f.StateEvents(kOwner, 5, 1);
  f.Event("native-frame-clock", {"5", "91", "1", "1", "2", "3"});
  for (int value = 2; value <= 127; ++value) f.StateEvents(kOwner, 5, value);
  f.PopupEvent(kOwner, 5);
  release.Release();
  ASSERT_EQ(std::future_status::ready, popup.wait_for(std::chrono::seconds(3)));
  f.sink->Retire();
  f.sink->Wait();
  EXPECT_EQ(1u, handler->cursors.size());
  EXPECT_EQ(1u, handler->ime.size());
  ExpectState(*handler, 0, 127);
  EXPECT_EQ((std::vector<std::string>{"configured:5", "timing:91", "cursor:5",
                                      "ime:5", "popup:5", "closed"}), handler->events);
}

// The guest never repeats an unchanged cursor, so a resize or navigation behind
// a pending one must not lose it: the app would keep showing the older cursor.
TEST(GuestStreamClient, PendingCursorAndImeBoundsSurviveGeometryAndDocumentChanges) {
  for (bool navigate : {false, true}) {
    SCOPED_TRACE(navigate);
    StreamFixture f;
    CefRefPtr<Handler> handler = new Handler;
    handler->record_state = true;
    auto release = handler->GateConfiguration();
    auto entered = handler->entered.get_future();
    auto popup = handler->WatchNextPopup();
    ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
    f.Event("configured", {"5", "10", "10", "1"});
    ASSERT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
    f.StateEvents(kOwner, 5, 7);
    Owner owner = kOwner;
    if (navigate) { ++owner.document; f.sink->OwnerChanged(owner); }
    f.Event("configured", {"6", "20", "20", "1"}, owner);
    f.PopupEvent(owner, 6);
    release.Release();
    ASSERT_EQ(std::future_status::ready, popup.wait_for(std::chrono::seconds(3)));
    f.sink->Retire();
    f.sink->Wait();
    EXPECT_EQ(1u, handler->cursors.size());
    ExpectState(*handler, 0, 7);
    EXPECT_EQ((std::vector<std::string>{"configured:5", "cursor:5", "ime:5",
                                        "configured:6", "popup:6", "closed"}), handler->events);
  }
}

TEST(GuestStreamClient, ClaimedCursorAndLatestPendingCursorOwnIndependentPayloads) {
  std::promise<void> entered, leave;
  auto entered_future = entered.get_future(), leave_future = leave.get_future();
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  handler->record_state = true;
  ScopedCallbackRelease release(leave);
  handler->on_cursor = [&, receiver = handler.get()] {
    if (receiver->cursors.size() == 1) {
      entered.set_value();
      leave_future.wait();
    }
  };
  auto popup = handler->WatchNextPopup();
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"5", "10", "10", "1"});
  f.StateEvents(kOwner, 5, 1);
  ASSERT_EQ(std::future_status::ready, entered_future.wait_for(std::chrono::seconds(3)));
  for (int value = 2; value <= 127; ++value) f.StateEvents(kOwner, 5, value);
  f.PopupEvent(kOwner, 5);
  release.Release();
  ASSERT_EQ(std::future_status::ready, popup.wait_for(std::chrono::seconds(3)));
  f.sink->Retire();
  f.sink->Wait();
  ASSERT_EQ(2u, handler->cursors.size());
  EXPECT_EQ(std::string(16, '\1'), handler->cursors[0].pixels);
  EXPECT_EQ(std::string(16, static_cast<char>(127)), handler->cursors[1].pixels);
  EXPECT_EQ((std::vector<std::string>{"configured:5", "cursor:5", "cursor:5",
                                      "ime:5", "popup:5", "closed"}), handler->events);
}

TEST(GuestStreamClient, SinkAlreadyOwnsRefereeAtAttachmentPublication) {
  for (bool terminal : {false, true}) {
    StreamFixture f;
    const auto original = f.referee;
    f.publish = [&] {
      // The terminal path can remove the view entry before OwnerChanged.
      // Only call the sink after verifying the test won't dereference null
      // on the unfixed code.
      EXPECT_GT(original.use_count(), 2);
      if (original.use_count() <= 2) return;
      if (terminal) {
        f.referee.reset();
        f.sink->Retire();
      } else {
        f.sink->Revoke();
      }
      EXPECT_FALSE(original->NextInteraction());
    };
    CefRefPtr<Handler> handler = new Handler;
    f.stream->Start(handler, 2, 1024);
  }
}

TEST(GuestNativeInput, HeldTouchesCancelOriginalLastEventOnceBeforeEpochReuse) {
  for (bool close : {false, true}) for (bool release_first : {false, true}) {
    SCOPED_TRACE(close);
    SCOPED_TRACE(release_first);
    auto referee = std::make_shared<ViewReferee>(kOwner.view);
    Input input(referee);
    std::vector<CefTouchEvent> delivered;
    auto send = [&](const CefTouchEvent& event) { delivered.push_back(event); };
    CefTouchEvent event;
    event.id = 7; event.type = CEF_TET_PRESSED; event.x = 10; event.y = 20;
    input.DispatchTouch(kOwner, 5, event, send);
    event.type = CEF_TET_MOVED; event.x = 30; event.y = 40;
    input.DispatchTouch(kOwner, 5, event, send);
    if (release_first) {
      event.type = CEF_TET_RELEASED;
      input.DispatchTouch(kOwner, 5, event, send);
    }
    if (close) referee->BeginClose();
    else referee->Advance(kOwner, 6);
    ASSERT_EQ(3u, delivered.size());
    EXPECT_EQ(release_first ? CEF_TET_RELEASED : CEF_TET_CANCELLED, delivered.back().type);
    EXPECT_EQ(7, delivered.back().id);
    EXPECT_EQ(30, delivered.back().x);
    EXPECT_EQ(40, delivered.back().y);
    if (!close) {
      event.type = CEF_TET_PRESSED;
      input.DispatchTouch(kOwner, 6, event, send);
      ASSERT_EQ(4u, delivered.size());
      EXPECT_EQ(CEF_TET_PRESSED, delivered.back().type);
    }
    referee->BeginClose();
    EXPECT_EQ(close ? 3u : 5u, delivered.size());
  }
}

TEST(GuestNativeInput, MouseCaptureClearsBeforeNativeReentryAndHasOneEnding) {
  for (bool explicit_loss : {false, true}) for (bool release_first : {false, true}) {
    auto referee = std::make_shared<ViewReferee>(kOwner.view);
    Input input(referee);
    unsigned lost = 0;
    auto native_lost = [&] {
      ++lost;
      // A reentrant retirement sees cleared capture state, not another loss.
      referee->Advance(kOwner, 6);
    };
    input.DispatchButton(kOwner, 5, MBT_LEFT, "left-target", false, native_lost);
    input.DispatchButton(kOwner, 5, MBT_RIGHT, "right-target", false, native_lost);
    if (release_first) {
      input.DispatchButton(kOwner, 5, MBT_LEFT, "left-target", true, native_lost);
      input.DispatchButton(kOwner, 5, MBT_RIGHT, "right-target", true, native_lost);
    } else if (explicit_loss) {
      input.CaptureLost("unknown-target", native_lost);
      EXPECT_EQ(0u, lost);
      input.CaptureLost({}, native_lost);
    }
    referee->Advance(kOwner, 6);
    EXPECT_EQ(release_first ? 0u : 1u, lost);
    input.DispatchButton(kOwner, 6, MBT_LEFT, "replacement", false, native_lost);
    referee->BeginClose();
    EXPECT_EQ(release_first ? 1u : 2u, lost);
    referee->BeginClose();
    EXPECT_EQ(release_first ? 1u : 2u, lost);
  }
}

TEST(GuestNativeInput, HeldKeyEndsOnceOnItsOriginalTargetBeforeEpochReuse) {
  for (bool release_first : {false, true}) {
    SCOPED_TRACE(release_first);
    auto referee = std::make_shared<ViewReferee>(kOwner.view);
    Input input(referee);
    std::vector<std::pair<std::string, cef_key_event_type_t>> delivered;
    CefKeyEvent event;
    event.type = KEYEVENT_RAWKEYDOWN;
    event.native_key_code = 25;
    event.windows_key_code = 'W';
    auto send = [&](const char* target, const CefKeyEvent& key) {
      delivered.emplace_back(target, key.type);
      EXPECT_EQ(25, key.native_key_code);
      EXPECT_EQ('W', key.windows_key_code);
    };
    auto original = [&](const CefKeyEvent& key) { send("original", key); };
    auto replacement = [&](const CefKeyEvent& key) { send("replacement", key); };
    input.DispatchKey(kOwner, 5, "original", event, original);
    event.type = KEYEVENT_KEYUP;
    if (release_first)
      input.DispatchKey(kOwner, 5, "original", event, original);
    referee->Advance(kOwner, 6);
    input.DispatchKey(kOwner, 6, "replacement", event, replacement);
    EXPECT_EQ((std::vector<std::pair<std::string, cef_key_event_type_t>>{
                  {"original", KEYEVENT_RAWKEYDOWN}, {"original", KEYEVENT_KEYUP}}), delivered);
    event.type = KEYEVENT_RAWKEYDOWN;
    input.DispatchKey(kOwner, 6, "replacement", event, replacement);
    referee->BeginClose();
    ASSERT_EQ(4u, delivered.size());
    EXPECT_EQ(std::make_pair(std::string("replacement"), KEYEVENT_KEYUP), delivered.back());
  }
}

TEST(GuestNativeInput, RetiringTargetLeavesOtherTargetHoldsActive) {
  auto referee = std::make_shared<ViewReferee>(kOwner.view);
  Input input(referee);
  std::vector<std::string> endings;
  auto unexpected_loss = [] { ADD_FAILURE() << "unexpected capture loss"; };
  auto original = [&](const CefKeyEvent& event) {
    if (event.type == KEYEVENT_KEYUP) endings.push_back("original-key");
  };
  auto survivor = [&](const CefKeyEvent& event) {
    if (event.type == KEYEVENT_KEYUP) endings.push_back("survivor-key");
  };
  auto lost = [&] {
    endings.push_back("original-capture");
    input.RetireTarget("original", unexpected_loss);
  };
  CefKeyEvent event;
  event.native_key_code = 25;
  event.type = KEYEVENT_RAWKEYDOWN;
  input.DispatchKey(kOwner, 5, "original", event, original);
  input.DispatchKey(kOwner, 5, "survivor", event, survivor);
  input.DispatchButton(kOwner, 5, MBT_LEFT, "original", false, lost);
  input.RetireTarget("original", unexpected_loss);
  EXPECT_EQ((std::vector<std::string>{"original-key", "original-capture"}), endings);
  event.type = KEYEVENT_KEYUP;
  input.DispatchKey(kOwner, 5, "original", event, original);
  input.DispatchKey(kOwner, 5, "survivor", event, survivor);
  referee->BeginClose();
  EXPECT_EQ((std::vector<std::string>{"original-key", "original-capture", "survivor-key"}), endings);
}

TEST(GuestStreamClient, ReadyTimingDrainsBeforeGeometryAndLateTimingCannotFollow) {
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  auto release = handler->GateConfiguration();
  auto entered = handler->entered.get_future();
  auto popup = handler->WatchNextPopup();
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"5", "10", "10", "1"});
  EXPECT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
  f.Event("native-frame-clock", {"5", "91", "1", "1", "2", "3"});
  f.Event("configured", {"6", "10", "10", "1"});
  f.Event("native-frame-clock", {"5", "92", "1", "1", "2", "3"});
  // The popup is queued after the late receipt attempt on the same lane.
  f.Event("popup", {"6", "1", "0", "0", "3", "3", "DIP"});
  release.Release();
  ASSERT_EQ(std::future_status::ready, popup.wait_for(std::chrono::seconds(3)));
  f.sink->Retire();
  f.sink->Wait();
  EXPECT_EQ(1u, handler->receipts);
  EXPECT_EQ(91u, handler->last_epoch);
  EXPECT_EQ((std::vector<std::string>{"configured:5", "timing:91", "configured:6", "closed"}),
            handler->events);
}

TEST(GuestStreamClient, ReadyTimingDrainsBeforeCloseAndLateTimingCannotFollow) {
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  auto release = handler->GateConfiguration();
  auto entered = handler->entered.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"5", "10", "10", "1"});
  EXPECT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
  f.Event("native-frame-clock", {"5", "91", "1", "1", "2", "3"});
  f.sink->Revoke();
  f.Event("native-frame-clock", {"5", "92", "1", "1", "2", "3"});
  f.sink->Retire();
  release.Release();
  f.sink->Wait();
  EXPECT_EQ((std::vector<std::string>{"configured:5", "timing:91", "closed"}), handler->events);
}

TEST(GuestStreamClient, ReadyTimingIsLatestWinsWithinButNotAcrossEpochs) {
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  auto release = handler->GateConfiguration();
  auto entered = handler->entered.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"5", "10", "10", "1"});
  ASSERT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
  f.Event("native-frame-clock", {"5", "90", "1", "1", "2", "3"});
  f.Event("native-frame-clock", {"5", "91", "1", "1", "2", "3"});
  f.Event("configured", {"6", "10", "10", "1"});
  f.Event("native-frame-clock", {"6", "92", "1", "1", "2", "3"});
  f.sink->Revoke();
  f.sink->Retire();
  release.Release();
  f.sink->Wait();
  EXPECT_EQ(2u, handler->receipts);
  EXPECT_EQ((std::vector<std::string>{"configured:5", "timing:91", "timing:92", "closed"}),
            handler->events);
}

TEST(GuestStreamClient, DelayedSampleDoesNotReplaceQueuedEpochClear) {
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  auto release = handler->GateConfiguration();
  auto entered = handler->entered.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"5", "10", "10", "1"});
  ASSERT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
  release.Release();
  std::vector<std::pair<uint64_t, uint64_t>> sent;
  std::vector<ExtensionCompletion> completions;
  f.owned_call = [&](Feature, Owner, std::string, std::string payload,
                     ExtensionCompletion completion) {
    std::vector<std::string> fields;
    if (!UnpackFields(payload, 10, &fields)) return false;
    uint64_t epoch = 0, reference = 0;
    if (!ParseUnsigned(fields[1], &epoch) || !ParseUnsigned(fields[2], &reference)) return false;
    sent.emplace_back(epoch, reference);
    completions.push_back(std::move(completion));
    return true;
  };
  const auto sample = [&](uint64_t epoch) {
    return f.stream->ReportPresentationFeedback(kOwner.document, 5, epoch,
        10, 11, 12, 13, 14, 15, 16666666, 1);
  };
  ASSERT_TRUE(sample(9));
  ASSERT_TRUE(f.stream->ReportPresentationFeedback(kOwner.document, 5, 9,
      0, 0, 0, 0, 0, 0, 0, 0));
  sample(9);
  ASSERT_EQ(1u, completions.size());
  auto first = completions.front();
  first(ProviderResult::kOk, 0, {});
  EXPECT_EQ((decltype(sent){{9, 10}, {9, 0}}), sent);
  ASSERT_EQ(2u, completions.size());
  sample(9);
  ASSERT_TRUE(sample(10));
  auto clear = completions.back();
  clear(ProviderResult::kOk, 0, {});
  EXPECT_EQ((decltype(sent){{9, 10}, {9, 0}, {10, 10}}), sent);
}

TEST(GuestStreamClient, TimingCallsShareRefereeAndRetireLatestPendingWithoutRevival) {
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  auto release = handler->GateConfiguration();
  auto entered = handler->entered.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"5", "10", "10", "1"});
  ASSERT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
  std::vector<ExtensionCompletion> completions;
  std::vector<uint64_t> epochs;
  f.owned_call = [&](Feature feature, Owner owner, std::string operation,
      std::string payload, ExtensionCompletion completion) {
    EXPECT_EQ(Feature::kStream, feature);
    EXPECT_EQ(kOwner, owner);
    EXPECT_EQ("presentation-timing", operation);
    std::vector<std::string> fields;
    EXPECT_TRUE(UnpackFields(payload, 10, &fields));
    uint64_t epoch = 0;
    EXPECT_TRUE(ParseUnsigned(fields[1], &epoch));
    epochs.push_back(epoch);
    completions.push_back(std::move(completion));
    return true;
  };
  auto clear = [&](uint64_t generation, uint64_t epoch) {
    return f.stream->ReportPresentationFeedback(kOwner.document, generation, epoch,
        0, 0, 0, 0, 0, 0, 0, 0);
  };
  ASSERT_TRUE(clear(5, 1));
  for (uint64_t epoch = 2; epoch <= 100000; ++epoch) ASSERT_TRUE(clear(5, epoch));
  ASSERT_EQ(1u, completions.size());
  auto first = completions[0];
  first(ProviderResult::kOk, 0, {});
  EXPECT_EQ((std::vector<uint64_t>{1, 100000}), epochs);
  ASSERT_TRUE(clear(5, 100001));
  // A single shared-referee boundary must retire both the active call and its
  // pending replacement, without needing adapter-specific cancellation.
  f.referee->Advance(kOwner, 6, true);
  completions[1](ProviderResult::kOk, 0, {});
  first(ProviderResult::kFailed, 0, {});
  EXPECT_EQ((std::vector<uint64_t>{1, 100000}), epochs);
  f.Event("configured", {"6", "10", "10", "1"});
  ASSERT_TRUE(clear(6, 100002));
  ASSERT_EQ(3u, completions.size());
  completions[2](ProviderResult::kOk, 0, {});
  f.sink->Revoke();
  f.sink->Retire();
  release.Release();
  f.sink->Wait();
  EXPECT_EQ((std::vector<uint64_t>{1, 100000, 100002}), epochs);
}

TEST(GuestStreamClient, ConfigurationGateReleasesOnScopeExit) {
  std::promise<void> gate;
  auto waiter = gate.get_future();
  {
    ScopedCallbackRelease release(gate);
    EXPECT_EQ(std::future_status::timeout, waiter.wait_for(std::chrono::seconds(0)));
  }
  EXPECT_EQ(std::future_status::ready, waiter.wait_for(std::chrono::seconds(0)));
}

TEST(GuestStreamClient, RetiredTimingPromotesLiveReplacementForNewGeometry) {
  std::vector<std::string> generations;
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  f.owned_call = [&](Feature, Owner, std::string operation, std::string payload,
                     ExtensionCompletion) {
    EXPECT_EQ("presentation-timing", operation);
    std::vector<std::string> fields;
    if (UnpackFields(payload, 10, &fields)) generations.push_back(fields[0]);
    return true;
  };
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"4", "10", "10", "1"});
  const auto report = [&](uint64_t generation, uint64_t epoch) {
    return f.stream->ReportPresentationFeedback(kOwner.document, generation,
                                                epoch, 0, 0, 0, 0, 0, 0, 0, 0);
  };
  // This earlier retirement runs after the adapter publishes generation 6,
  // but before the old active call's retirement effect gets its turn.
  ASSERT_NE(0u, f.referee->Admit({kOwner, 4, ViewReferee::Kind::kPublication, 1},
      [&](ViewReferee::Outcome outcome) {
        EXPECT_EQ(ViewReferee::Outcome::kRetired, outcome);
        EXPECT_TRUE(f.stream->ReportPresentationFeedback(kOwner.document, 6,
                                                          2, 0, 0, 0, 0, 0, 0, 0, 0));
      }));
  ASSERT_TRUE(report(4, 1));
  f.Event("configured", {"6", "10", "10", "1"});
  EXPECT_EQ((std::vector<std::string>{"4", "6"}), generations);
}

TEST(GuestStreamClient, EarlyResourceSurvivesOwnerAndGeometryAdvance) {
  const Owner replacement{kOwner.view, kOwner.document + 1, 4, 5};
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"4", "2", "2", "1"});

  FrameInfo info;
  info.owner = replacement;
  info.generation = 6;
  info.token = info.sequence = 1;
  info.width = info.height = 2;
  info.stride = 8;
  info.bytes = 16;
  std::string description, packet, configuration;
  ASSERT_TRUE(PackFrame(info, &description));
  ASSERT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &packet));
  ASSERT_TRUE(PackFields({"6", "2", "2", "1"}, &configuration));
  Resource resource;
  resource.envelope = {Message::kExtensionResource, {}, 0, replacement, std::move(packet)};
  resource.handles.emplace_back(memfd_create("early-resource", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(resource.handles.front().is_valid());
  ASSERT_EQ(0, ftruncate(resource.handles.front().get(), 16));
  ASSERT_EQ(0, fcntl(resource.handles.front().get(), F_ADD_SEALS,
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  f.sink->Resource(std::move(resource));
  f.sink->OwnerChanged(replacement);
  f.sink->Event(replacement, "configured", configuration);
  f.sink->Event(replacement, "frame", description);
  f.sink->Retire();
  f.sink->Wait();
  auto picture = handler->picture.get_future();
  ASSERT_EQ(std::future_status::ready, picture.wait_for(std::chrono::seconds(0)));
  EXPECT_EQ(1u, picture.get()->GetSequence());
}

TEST(GuestStreamClient, ImportedFrameDrainsBeforeSwitchOrClose) {
  for (bool close : {false, true}) {
    SCOPED_TRACE(close);
    StreamFixture f;
    CefRefPtr<Handler> handler = new Handler;
    auto release = handler->GateConfiguration();
    auto entered = handler->entered.get_future(), advanced = handler->advanced.get_future();
    ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
    f.Event("configured", {"5", "2", "2", "1"});
    EXPECT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
    FrameInfo info;
    info.owner = kOwner;
    info.generation = 5;
    info.token = info.sequence = 1;
    info.width = info.height = 2;
    info.stride = 8;
    info.bytes = 16;
    std::string description, packet;
    ASSERT_TRUE(PackFrame(info, &description));
    ASSERT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &packet));
    Resource resource;
    resource.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
    resource.handles.emplace_back(memfd_create("referee-ready-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    ASSERT_TRUE(resource.handles.front().is_valid());
    ASSERT_EQ(0, ftruncate(resource.handles.front().get(), 16));
    ASSERT_EQ(0, fcntl(resource.handles.front().get(), F_ADD_SEALS,
        F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
    f.sink->Resource(std::move(resource));
    f.sink->Event(kOwner, "frame", description);
    if (close) {
      f.sink->Revoke();
      f.sink->Retire();
      release.Release();
    } else {
      f.Event("configured", {"6", "2", "2", "1"});
      release.Release();
      EXPECT_EQ(std::future_status::ready, advanced.wait_for(std::chrono::seconds(3)));
      f.sink->Retire();
    }
    f.sink->Wait();
    // Even when the callback lane was blocked, the complete imported picture
    // belonged to the old epoch before retirement, not to its replacement.
    const auto expected = close ?
        std::vector<std::string>{"configured:5", "frame:1", "closed"} :
        std::vector<std::string>{"configured:5", "frame:1", "configured:6", "closed"};
    EXPECT_EQ(expected, handler->events);
    auto delivered = handler->picture.get_future();
    EXPECT_EQ(std::future_status::ready, delivered.wait_for(std::chrono::seconds(0)));
    if (delivered.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
      EXPECT_FALSE(CanTargetFrame(f.stream, delivered.get()));
  }
}

TEST(GuestStreamClient, LateHalfDoesNotCompleteRetiredFrameTwice) {
  StreamFixture f;
  std::vector<std::pair<Owner, std::string>> released;
  f.release = [&](Feature feature, Owner owner, std::string payload) {
    EXPECT_EQ(Feature::kStream, feature);
    released.emplace_back(owner, std::move(payload));
    return true;
  };
  CefRefPtr<Handler> handler = new Handler;
  ASSERT_TRUE(f.stream->Start(handler, 1, 16));
  f.Event("configured", {"4", "2", "2", "1"});

  FrameInfo info;
  info.owner = kOwner;
  info.generation = 4;
  info.token = info.sequence = 1;
  info.width = info.height = 2;
  info.stride = 8;
  info.bytes = 16;
  std::string description, packet;
  ASSERT_TRUE(PackFrame(info, &description));
  ASSERT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &packet));
  auto delivered = handler->picture.get_future();
  f.sink->Event(kOwner, "frame", description);
  f.sink->OwnerChanged({1, 3, 4, 5});
  ASSERT_EQ(1u, released.size());
  EXPECT_EQ(kOwner, released.front().first);

  Resource late;
  late.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
  late.handles.emplace_back(memfd_create("retired-frame-fixture", MFD_CLOEXEC));
  ASSERT_TRUE(late.handles.back().is_valid());
  f.sink->Resource(std::move(late));
  EXPECT_EQ(1u, released.size()) << "late resource recreated an already retired lease";
  EXPECT_EQ("retired:1", released.front().second);
  f.sink->Retire();
  f.sink->Wait();
  EXPECT_EQ(std::future_status::timeout, delivered.wait_for(std::chrono::seconds(0)));
}

TEST(GuestStreamClient, SwitchDuringImportWaitsForStorageSafetyWithoutDeliveringUnreadyFrame) {
  std::promise<void> importing, allow_import;
  auto entered = importing.get_future(), resume = allow_import.get_future();
  struct ImportGate { std::promise<void>* entered; std::future<void>* resume; };
  static ImportGate gate;
  gate = {&importing, &resume};
  StreamFixture f([](FrameInfo info, std::vector<base::ScopedFD> handles,
      std::shared_ptr<media::GpuRetirements>, std::function<void()> release,
      std::function<void()>, std::shared_ptr<FrameMembership> membership) {
    gate.entered->set_value();
    gate.resume->wait();
    // The fake importer preserves the native import's independent reference
    // and final release, without requiring a real GPU in this ordering proof.
    info.stride = 8;
    return ImportFrame(info, std::move(handles.front()), std::move(release), std::move(membership));
  });
  std::promise<std::string> released;
  auto credit = released.get_future();
  f.release = [&](Feature, Owner original, std::string payload) {
    EXPECT_EQ(kOwner, original);
    released.set_value(std::move(payload));
    return true;
  };
  CefRefPtr<Handler> handler = new Handler;
  auto picture = handler->picture.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 1, 16));
  f.Event("configured", {"4", "2", "2", "1"});
  FrameInfo info;
  info.owner = kOwner; info.generation = 4; info.token = info.sequence = 1;
  info.width = info.height = 2; info.bytes = 16;
  info.gpu = {123, media::kGpuArgb8888, 0, {{8, 0, 16}}};
  std::string description, packet;
  ASSERT_TRUE(PackFrame(info, &description));
  ASSERT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &packet));
  Resource resource;
  resource.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
  resource.handles.emplace_back(memfd_create("held-import", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(resource.handles.front().is_valid());
  ASSERT_EQ(0, ftruncate(resource.handles.front().get(), 16));
  ASSERT_EQ(0, fcntl(resource.handles.front().get(), F_ADD_SEALS,
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  resource.handles.emplace_back(eventfd(1, EFD_CLOEXEC));
  f.sink->Event(kOwner, "frame", description);
  std::thread worker([&] { f.sink->Resource(std::move(resource)); });
  EXPECT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
  f.Event("configured", {"6", "2", "2", "1"});
  EXPECT_EQ(std::future_status::timeout, credit.wait_for(std::chrono::seconds(0)));
  allow_import.set_value();
  worker.join();
  ASSERT_EQ(std::future_status::ready, credit.wait_for(std::chrono::seconds(3)));
  EXPECT_EQ("retired:1", credit.get());
  f.sink->Retire();
  f.sink->Wait();
  EXPECT_EQ(std::future_status::timeout, picture.wait_for(std::chrono::seconds(0)));
}

TEST(GuestStreamClient, ImportedCpuFrameBelongsOnlyToItsDeliveringStream) {
  StreamFixture a, b;
  CefRefPtr<Handler> ha = new Handler, hb = new Handler;
  auto delivered = ha->picture.get_future();
  ASSERT_TRUE(a.stream->Start(ha, 2, 1024));
  ASSERT_TRUE(b.stream->Start(hb, 2, 1024));
  a.Event("configured", {"4", "10", "10", "1"});
  b.Event("configured", {"4", "10", "10", "1"});

  FrameInfo info;
  info.owner = kOwner;
  info.generation = 4;
  info.token = info.sequence = 1;
  info.width = info.height = 2;
  info.stride = 8;
  info.bytes = 16;
  base::ScopedFD pixels(memfd_create("stream-cpu-fixture", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(pixels.is_valid());
  ASSERT_EQ(0, ftruncate(pixels.get(), 16));
  ASSERT_EQ(0, fcntl(pixels.get(), F_ADD_SEALS,
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  std::string description, packet;
  ASSERT_TRUE(PackFrame(info, &description));
  ASSERT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &packet));
  Resource resource;
  resource.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
  resource.handles.push_back(std::move(pixels));
  a.sink->Resource(std::move(resource));
  a.sink->Event(kOwner, "frame", std::move(description));
  ASSERT_EQ(std::future_status::ready, delivered.wait_for(std::chrono::seconds(3)));
  auto cpu = delivered.get();
  ASSERT_TRUE(cpu);
  ASSERT_FALSE(cpu->GetGpuBuffer());
  EXPECT_TRUE(CanTargetFrame(a.stream, cpu)) << "delivering stream rejected its CPU frame";
  EXPECT_FALSE(CanTargetFrame(b.stream, cpu)) << "foreign CPU frame was accepted";
}

TEST(GuestStreamClient, CpuObservationCarriesExactEpochAndTokenOnlyAfterTheCurrentCallbackReturns) {
  for (int change : {0, 1, 2}) {
    const bool replace_in_callback = change == 1;
    const bool rearm_same_generation = change == 2;
    StreamFixture f;
    CefRefPtr<Handler> handler = new Handler;
    std::promise<void> entered, leave;
    auto entered_future = entered.get_future();
    auto leave_future = leave.get_future();
    std::atomic<unsigned> observations{0};
    std::promise<void> observed;
    auto observed_future = observed.get_future();
    f.call = [&](Feature, std::string operation, std::string payload, ExtensionCompletion) {
      if (operation == "picture-observed") {
        std::vector<std::string> fields;
        EXPECT_TRUE(UnpackFields(payload, 3, &fields));
        EXPECT_EQ((std::vector<std::string>{"4", rearm_same_generation ? "10" : "9", "1"}), fields);
        ++observations;
        observed.set_value();
      }
      return true;
    };
    handler->on_frame = [&](uint64_t) {
      entered.set_value();
      leave_future.wait();
      if (replace_in_callback) f.Event("configured", {"6", "2", "2", "1", "observe-cpu", "9"});
    };
    auto delivered = handler->picture.get_future();
    ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
    f.Event("configured", {"4", "2", "2", "1", "observe-cpu", "9"});
    if (rearm_same_generation)
      f.Event("configured", {"4", "2", "2", "1", "observe-cpu", "10"});
    FrameInfo info;
    info.owner = kOwner; info.generation = 4; info.token = info.sequence = 1;
    info.width = info.height = 2; info.stride = 8; info.bytes = 16;
    info.has_reference = true; info.reference_time_us = 10; info.source_time_us = 1;
    std::string description, packet;
    ASSERT_TRUE(PackFrame(info, &description));
    ASSERT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &packet));
    Resource resource;
    resource.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
    resource.handles.emplace_back(memfd_create("observation", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    ASSERT_EQ(0, ftruncate(resource.handles[0].get(), 16));
    ASSERT_EQ(0, fcntl(resource.handles[0].get(), F_ADD_SEALS,
        F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
    f.sink->Event(kOwner, "frame", description);
    f.sink->Resource(std::move(resource));
    ASSERT_EQ(std::future_status::ready, entered_future.wait_for(std::chrono::seconds(3)));
    EXPECT_EQ(0u, observations.load());
    leave.set_value();
    ASSERT_EQ(std::future_status::ready, delivered.wait_for(std::chrono::seconds(3)));
    if (!replace_in_callback)
      ASSERT_EQ(std::future_status::ready, observed_future.wait_for(std::chrono::seconds(3)));
    f.sink->Retire(); f.sink->Wait();
    EXPECT_EQ(replace_in_callback ? 0u : 1u, observations.load());
    if (rearm_same_generation)
      EXPECT_EQ(1, std::count(handler->events.begin(), handler->events.end(), "configured:4"));
  }
}

TEST(GuestStreamClient, PrivateCpuRearmDoesNotAcknowledgeOldSameGenerationFrames) {
  std::promise<void> entered, leave, last_frame;
  auto entered_future = entered.get_future();
  auto leave_future = leave.get_future();
  auto last_frame_future = last_frame.get_future();
  std::vector<std::vector<std::string>> acknowledgements;
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  handler->on_frame = [&](uint64_t sequence) {
    if (sequence == 1) {
      entered.set_value();
      leave_future.wait();
    }
    if (sequence == 4) last_frame.set_value();
  };
  f.call = [&](Feature feature, std::string operation, std::string payload, ExtensionCompletion) {
    if (operation == "picture-observed") {
      EXPECT_EQ(Feature::kStream, feature);
      std::vector<std::string> fields;
      EXPECT_TRUE(UnpackFields(payload, 3, &fields));
      acknowledgements.push_back(std::move(fields));
    }
    return true;
  };
  ASSERT_TRUE(f.stream->Start(handler, 4, 1024));
  f.Event("configured", {"4", "2", "2", "1", "observe-cpu", "9"});
  auto frame = [&](uint64_t token) {
    FrameInfo info;
    info.owner = kOwner; info.generation = 4; info.token = info.sequence = token;
    info.width = info.height = 2; info.stride = 8; info.bytes = 16;
    info.has_reference = true; info.reference_time_us = 10 + token; info.source_time_us = token;
    std::string description, packet;
    EXPECT_TRUE(PackFrame(info, &description));
    EXPECT_TRUE(PackExtension({Feature::kStream, token, "frame", description}, &packet));
    Resource resource;
    resource.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
    resource.handles.emplace_back(memfd_create("cpu-rearm", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    EXPECT_EQ(0, ftruncate(resource.handles[0].get(), 16));
    EXPECT_EQ(0, fcntl(resource.handles[0].get(), F_ADD_SEALS,
        F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
    f.sink->Event(kOwner, "frame", std::move(description));
    return resource;
  };
  f.sink->Resource(frame(1));
  EXPECT_EQ(std::future_status::ready, entered_future.wait_for(std::chrono::seconds(3)));
  // Token 1 is in the app callback. Token 2's control announcement is also
  // old, even though its resource will arrive after the private re-arm.
  auto late_resource = frame(2);
  f.Event("observe-cpu", {"4", "10"});
  f.sink->Resource(std::move(late_resource));
  f.sink->Resource(frame(3));
  f.sink->Resource(frame(4));
  leave.set_value();
  EXPECT_EQ(std::future_status::ready, last_frame_future.wait_for(std::chrono::seconds(3)));
  f.sink->Retire();
  f.sink->Wait();
  EXPECT_EQ((std::vector<std::vector<std::string>>{{"4", "10", "3"}}), acknowledgements);
  EXPECT_EQ((std::vector<std::string>{"configured:4", "frame:1", "frame:2", "frame:3", "frame:4", "closed"}),
            handler->events);
}

TEST(GuestStreamClient, CpuGenerationRetiresIncompleteGpuJoinExactlyOnce) {
  StreamFixture f;
  int retired = 0;
  f.release = [&](Feature feature, Owner owner, std::string payload) {
    EXPECT_EQ(Feature::kStream, feature);
    EXPECT_EQ(kOwner, owner);
    if (payload == "retired:1") ++retired;
    return true;
  };
  CefRefPtr<Handler> handler = new Handler;
  auto delivered = handler->picture.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 1, 16));
  f.Event("configured", {"4", "2", "2", "1"});
  FrameInfo info;
  info.owner = kOwner;
  info.generation = 4;
  info.token = info.sequence = 1;
  info.width = info.height = 2;
  info.bytes = 16;
  info.gpu = {123, media::kGpuArgb8888, 0, {{8, 0, 16}}};
  auto packet = [&] {
    std::string description, payload;
    EXPECT_TRUE(PackFrame(info, &description));
    EXPECT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &payload));
    f.sink->Event(kOwner, "frame", std::move(description));
    return Envelope{Message::kExtensionResource, {}, 0, kOwner, std::move(payload)};
  };
  Resource old;
  old.envelope = packet();
  old.handles.emplace_back(memfd_create("retired-gpu", MFD_CLOEXEC));
  old.handles.emplace_back(eventfd(1, EFD_CLOEXEC));
  f.Event("configured", {"6", "2", "2", "1"});
  EXPECT_EQ(1, retired);
  f.sink->Resource(std::move(old));
  EXPECT_EQ(1, retired);

  info.generation = 6;
  info.token = info.sequence = 2;
  info.stride = 8;
  info.gpu = {};
  Resource cpu;
  cpu.envelope = packet();
  cpu.handles.emplace_back(memfd_create("replacement-cpu", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(cpu.handles.front().is_valid());
  ASSERT_EQ(0, ftruncate(cpu.handles.front().get(), 16));
  ASSERT_EQ(0, fcntl(cpu.handles.front().get(), F_ADD_SEALS,
                    F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  f.sink->Resource(std::move(cpu));
  ASSERT_EQ(std::future_status::ready, delivered.wait_for(std::chrono::seconds(3)));
  auto frame = delivered.get();
  ASSERT_TRUE(frame);
  EXPECT_FALSE(frame->GetGpuBuffer());
  EXPECT_EQ(2u, frame->GetSequence());
}

class TestCopier final : public media::GpuCopier {
 public:
  bool Copy(const media::GpuSource&, media::GpuAllocation* out) override {
    out->layout = {123, media::kGpuArgb8888, 0, {{8, 0, 16}}};
    out->planes.emplace_back(memfd_create("stream-pool-fixture", MFD_CLOEXEC));
    out->acquire.reset(eventfd(1, EFD_CLOEXEC));
    return out->planes.front().is_valid() && out->acquire.is_valid();
  }
};

TEST(GuestStreamClient, BadFenceRetiresOriginalProducerPoolAndReportsUnavailable) {
  media::GpuPool pool(std::make_unique<TestCopier>());
  ASSERT_TRUE(pool.Configure(2, 32));
  base::ScopedFD source_fd(memfd_create("stream-pool-source", MFD_CLOEXEC));
  ASSERT_TRUE(source_fd.is_valid());
  ASSERT_EQ(0, ftruncate(source_fd.get(), 16));
  media::GpuSource source;
  source.width = source.height = source.coded_width = source.coded_height = 2;
  source.format = media::kGpuArgb8888;
  source.planes = {{8, 0, 16}};
  source.handles = {source_fd.get()};
  auto sent = pool.Capture(kOwner, 4, 0, source, 1, {}, 0);
  ASSERT_TRUE(sent);

  StreamFixture f([](FrameInfo info, std::vector<base::ScopedFD> handles,
                     std::shared_ptr<media::GpuRetirements> retirements,
                     std::function<void()> release, std::function<void()> failed,
                     std::shared_ptr<FrameMembership> membership) {
    media::GpuAllocation allocation;
    allocation.layout = info.gpu;
    allocation.acquire = std::move(handles.back());
    handles.pop_back();
    allocation.planes = std::move(handles);
    return media::MakeValidatedGpuFrame(info, std::move(allocation), std::move(retirements),
        std::move(release), [](int) { return true; }, std::move(failed), std::move(membership));
  }, [](int) { return media::FenceState::kError; });
  f.release = [&](Feature feature, Owner owner, std::string payload) {
    EXPECT_EQ(Feature::kStream, feature);
    EXPECT_EQ("failed:" + std::to_string(sent->token), payload);
    if (!payload.starts_with("failed:")) return false;
    return pool.FailLease(owner, sent->token);
  };
  CefRefPtr<Handler> handler = new Handler;
  auto picture = handler->picture.get_future();
  auto unavailable = handler->unavailable.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 2, 32));
  f.Event("configured", {"4", "2", "2", "1"});
  std::string description, packet;
  ASSERT_TRUE(PackFrame(*sent, &description));
  ASSERT_TRUE(PackExtension({Feature::kStream, sent->token, "frame", description}, &packet));
  Resource resources;
  resources.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
  for (int fd : pool.Handles(sent->token)) resources.handles.emplace_back(fcntl(fd, F_DUPFD_CLOEXEC, 0));
  f.sink->Resource(std::move(resources));
  f.sink->Event(kOwner, "frame", std::move(description));
  ASSERT_EQ(std::future_status::ready, picture.wait_for(std::chrono::seconds(3)));
  auto frame = picture.get();
  EXPECT_TRUE(CanTargetFrame(f.stream, frame));
  StreamFixture foreign;
  CefRefPtr<Handler> other = new Handler;
  ASSERT_TRUE(foreign.stream->Start(other, 2, 32));
  foreign.Event("configured", {"4", "2", "2", "1"});
  EXPECT_FALSE(CanTargetFrame(foreign.stream, frame));
  base::ScopedFD fence(eventfd(1, EFD_CLOEXEC));
  ASSERT_TRUE(frame->GetGpuBuffer()->AddReleaseFence(fence.get()));
  frame = nullptr;
  ASSERT_EQ(std::future_status::ready, unavailable.wait_for(std::chrono::seconds(3)));
  EXPECT_TRUE(pool.Handles(sent->token).empty());
  EXPECT_FALSE(pool.Capture(kOwner, 4, 0, source, 2, {}, 0));
}
}  // namespace
}  // namespace alloy::guest::stream
