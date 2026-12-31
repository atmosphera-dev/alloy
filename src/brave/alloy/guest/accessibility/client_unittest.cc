// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/accessibility_client.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "brave/alloy/guest/accessibility/projection.h"
#include "brave/alloy/guest/stream/input.h"
#include "cef/include/cef_api_hash.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::accessibility {
namespace {
class Handler final : public AlloyGuestAccessibilityHandler {
 public:
  void OnUpdate(CefRefPtr<CefDictionaryValue> update) override {
    if (in_update_) in_update_();
    std::unique_lock lock(mutex_); ++updates_; last_ = update; cv_.notify_all();
    cv_.wait(lock, [this] { return !held_; });
  }
  void OnUnavailable() override {
    std::lock_guard lock(mutex_); ++unavailable_; cv_.notify_all();
  }
  void OnClosed() override {}
  bool AcceptsPartialTrees() override { ++asked_; return partial_; }
  bool partial_ = false;  // Set it before the start.
  int asked_ = 0;
  bool WaitUnavailable() {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5), [this] { return unavailable_ != 0; });
  }
  CefRefPtr<CefDictionaryValue> WaitUpdates(int count) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5), [&] { return updates_ >= count; }) ? last_ : nullptr;
  }
  // Runs in OnUpdate. Set it before an update can come.
  std::function<void()> in_update_;
  void Hold(bool held) { std::lock_guard lock(mutex_); held_ = held; cv_.notify_all(); }
  int unavailable() { std::lock_guard lock(mutex_); return unavailable_; }
  int updates() { std::lock_guard lock(mutex_); return updates_; }
 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  int unavailable_ = 0, updates_ = 0;
  bool held_ = false;  // The app is slow.
  CefRefPtr<CefDictionaryValue> last_;
  IMPLEMENT_REFCOUNTING(Handler);
};

class GuestAccessibilityClientBase : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_NE(cef_api_hash(CEF_API_VERSION, 0), nullptr);
    ExtensionEndpoint endpoint;
    endpoint.attach = [this](Feature feature, std::shared_ptr<ExtensionSink> sink) {
      EXPECT_EQ(feature, Feature::kAccessibility);
      sink_ = std::move(sink); sink_->OwnerChanged(owner_); return true;
    };
    endpoint.call = [this](Feature, std::string operation, std::string payload, ExtensionCompletion) {
      std::unique_lock lock(mutex_);
      calls_.push_back(operation + (payload.empty() ? "" : " " + payload)); cv_.notify_all();
      if (operation == "taken") cv_.wait(lock, [this] { return !reader_held_; });
      return true;
    };
    endpoint.interact = [](Feature, Owner, std::string, stream::InteractionData) { return uint64_t{5}; };
    endpoint.owned_call = [this](Feature feature, Owner owner, std::string operation,
                                std::string, ExtensionCompletion completion) {
      EXPECT_EQ(feature, Feature::kAccessibility); EXPECT_EQ(owner.view, owner_.view);
      EXPECT_EQ(operation, "resync");
      std::lock_guard lock(mutex_);
      ++requests_; complete_ = std::move(completion); cv_.notify_all(); return true;
    };
    client_ = MakeClient(std::move(endpoint)); handler_ = new Handler; handler_->partial_ = partial_;
    ASSERT_TRUE(client_->Start(handler_));
  }
  // An update with a tree in which nothing changed but what |removed| says.
  void PartialUpdate(int sequence, const std::string& removed) {
    auto json = Json(sequence, false);
    json.insert(json.find(R"("nodes":[{)"), R"("partial":true,"moved":[],"removed_nodes":[)" + removed + "],");
    Part(std::to_string(sequence), std::to_string(json.size()), "0", json);
  }
  void TearDown() override {
    if (handler_) handler_->Hold(false);
    { std::lock_guard lock(mutex_); reader_held_ = false; cv_.notify_all(); }
    if (sink_) { sink_->Retire(); sink_->Wait(); }
  }
  void Part(const std::string& sequence, const std::string& total,
            const std::string& offset, const std::string& content) {
    Part(sequence, total, offset, content, owner_);
  }
  void Part(const std::string& sequence, const std::string& total,
            const std::string& offset, const std::string& content, Owner owner) {
    std::string packed;
    ASSERT_TRUE(PackFields({sequence, total, offset, content}, &packed));
    sink_->Event(owner, "update-part", std::move(packed));
  }
  // An update that the model takes, sent as the guest does.
  std::string Update(int sequence, bool snapshot, const std::string& attributes = "{}",
                     Owner owner = {1, 1, 1, 1}) {
    const auto json = Json(sequence, snapshot, attributes);
    Part(std::to_string(sequence), std::to_string(json.size()), "0", json, owner);
    return json;
  }
  static std::string Json(int sequence, bool snapshot, const std::string& attributes = "{}") {
    return R"({"sequence":")" + std::to_string(sequence) + R"(","snapshot":)" +
        (snapshot ? "true" : "false") + R"(,"document":"1","geometry":"1","capture_us":"7","scale":1.0,)"
        R"("root_tree":"t","view_focused":true,"events":[],"removed":[],"trees":[{"id":"t","generation":"1",)"
        R"("parent":"","focused_tree":"","root":1,"focus":0,"loaded":true,"nodes":[{"id":1,"generation":"1",)"
        R"("role":"button","name":"n\u00e9 \ud83d\ude00","value":"","description":"","child_tree":"","ignored":false,)"
        R"("bounds_available":true,"bounds":[0.0,1.5,40.0,2.0],"children":[],"states":[],"actions":["focus"],)"
        R"("attributes":)" + attributes + "}]}]}";
  }
  // The client reads updates on a thread of its own.
  bool Until(const std::function<bool()>& reached) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5), reached);
  }
  bool WaitRequests(int count) { return Until([&] { return requests_ >= count; }); }
  bool WaitCalls(const std::vector<std::string>& calls) {
    if (Until([&] { return calls_ == calls; })) return true;
    std::lock_guard lock(mutex_);
    for (const auto& call : calls_) ADD_FAILURE() << call;
    return false;
  }
  int requests() { std::lock_guard lock(mutex_); return requests_; }
  void Complete(ProviderResult result, const std::string& value = {}) {
    ExtensionCompletion complete;
    { std::lock_guard lock(mutex_); complete = std::exchange(complete_, {}); }
    ASSERT_TRUE(complete); complete(result, 42, value);
  }
  uint64_t Act() {
    return client_->SendAction("app", 1, 1, "t", 1, 1, 1, "focus", "", 0, 0, 1);
  }
  std::mutex mutex_;
  std::condition_variable cv_;
  bool reader_held_ = false;
  std::vector<std::string> calls_;
  const Owner owner_{1, 1, 1, 1}, next_{1, 2, 2, 2};
  CefRefPtr<AlloyGuestAccessibility> client_;
  CefRefPtr<Handler> handler_;
  std::shared_ptr<ExtensionSink> sink_;
  ExtensionCompletion complete_;
  int requests_ = 0;
  bool partial_ = false;
};
class GuestAccessibilityClientOfChanges : public GuestAccessibilityClientBase {
 protected:
  GuestAccessibilityClientOfChanges() { partial_ = true; }
};

class GuestAccessibilityClient : public GuestAccessibilityClientBase,
                                 public testing::WithParamInterface<std::string> {};

TEST_F(GuestAccessibilityClientBase, ASlowHandlerDoesNotHoldUpTheGuest) {
  handler_->Hold(true);
  Update(1, true);
  ASSERT_TRUE(handler_->WaitUpdates(1));
  Update(2, false); Update(3, false);  // The app is still busy with the first one.
  EXPECT_TRUE(WaitCalls({"start", "taken 1", "taken 2", "taken 3"}));
  handler_->Hold(false);
  auto joined = handler_->WaitUpdates(2); ASSERT_TRUE(joined);
  EXPECT_EQ("1", joined->GetString("coalesced_updates").ToString());
  EXPECT_EQ("3", joined->GetString("sequence").ToString());
}

TEST_F(GuestAccessibilityClientBase, TheAppGetsTheSameValuesAsThroughJson) {
  const auto json = Update(1, true, R"({"i":-3,"zero":0,"d":0.0,"whole":120.0,"part":0.1,"large":1e+30,"t":true,)"
      R"("f":false,"s":"\u4e2d \"x\" \u0001","empty":"","ints":[1,-2],"none":[],"texts":["a",""]})");
  auto update = handler_->WaitUpdates(1); ASSERT_TRUE(update);
  auto before = stream::ParseDetails(json); ASSERT_TRUE(before);
  EXPECT_TRUE(update->IsEqual(before));
  auto attributes = update->GetList("trees")->GetDictionary(0)->GetList("nodes")->GetDictionary(0)->GetDictionary("attributes");
  EXPECT_EQ(VTYPE_INT, attributes->GetType("zero")); EXPECT_EQ(VTYPE_DOUBLE, attributes->GetType("d"));
  EXPECT_EQ(VTYPE_DOUBLE, attributes->GetType("whole")); EXPECT_EQ(VTYPE_LIST, attributes->GetType("none"));
  EXPECT_FALSE(update->IsReadOnly()); EXPECT_TRUE(update->SetInt("mine", 1));
}

// Pictures and input come on the session's thread, too. It never waits for the reader.
TEST_F(GuestAccessibilityClientBase, TheSessionGoesOnWhileATreeIsRead) {
  { std::lock_guard lock(mutex_); reader_held_ = true; }
  Update(1, true);
  ASSERT_TRUE(WaitCalls({"start", "taken 1"}));  // The reader stands still in this call.
  Update(2, false); Update(3, false);
  sink_->OwnerChanged({1, 2, 2, 2});
  sink_->OwnerChanged(owner_);  // Late word of the document before.
  EXPECT_EQ(Act(), 0u) << "the elements of the document before";
  sink_->Event(owner_, "update-part", "of the document before");
  { std::lock_guard lock(mutex_); reader_held_ = false; cv_.notify_all(); }
  std::string packed;
  ASSERT_TRUE(PackFields({"4", "4", "0", "oops"}, &packed));
  sink_->Event({1, 2, 2, 2}, "update-part", packed);
  EXPECT_TRUE(WaitRequests(1));
  // What waited for the reader belonged to the old document, and nobody missed it.
  EXPECT_TRUE(WaitCalls({"start", "taken 1"}));
}

// An app may act on an element as soon as it hears of it.
TEST_F(GuestAccessibilityClientBase, AnUpdateIsNotGivenOutBeforeItsElementsAreKnown) {
  std::vector<uint64_t> acted;
  handler_->in_update_ = [&] { acted.push_back(Act()); };
  handler_->Hold(true);
  Update(1, true);
  ASSERT_TRUE(handler_->WaitUpdates(1));
  // The app is busy while the page is replaced. The reader has the new tree, and stands still.
  sink_->OwnerChanged(next_);
  ASSERT_TRUE(WaitCalls({"start", "taken 1"}));
  { std::lock_guard lock(mutex_); reader_held_ = true; }
  Update(2, true, "{}", next_);
  ASSERT_TRUE(WaitCalls({"start", "taken 1", "taken 2"}));
  handler_->Hold(false);
  ASSERT_TRUE(handler_->WaitUpdates(2));
  EXPECT_EQ((std::vector<uint64_t>{5, 5}), acted);
}

// The reader can be behind. A failure ends what came before it, not what comes after.
TEST_F(GuestAccessibilityClientBase, AFailureLeavesLaterPartsAlone) {
  { std::lock_guard lock(mutex_); reader_held_ = true; }
  Update(1, true);
  ASSERT_TRUE(WaitCalls({"start", "taken 1"}));
  Part("2", "100", "0", "the beginning of an update that never ends");
  sink_->Event(owner_, "unavailable", {});
  const auto json = Json(3, true);
  Part("3", std::to_string(json.size()), "0", json.substr(0, 50));
  { std::lock_guard lock(mutex_); reader_held_ = false; cv_.notify_all(); }
  ASSERT_TRUE(handler_->WaitUnavailable());
  Part("3", std::to_string(json.size()), "50", json.substr(50));
  EXPECT_TRUE(WaitCalls({"start", "taken 1", "taken 3"}));
  EXPECT_EQ(requests(), 0);
}

TEST_F(GuestAccessibilityClientBase, AnUnreadableSnapshotDoesNotLeaveTheGuestWaiting) {
  Update(1, true);
  Part("2", "4", "0", "oops");
  ASSERT_TRUE(WaitRequests(1));
  Part("3", "4", "0", "oops");
  Complete(ProviderResult::kOk);
  EXPECT_TRUE(handler_->WaitUnavailable());
  EXPECT_TRUE(WaitCalls({"start", "taken 1", "taken 0"}));
  EXPECT_EQ(requests(), 1);
  Update(4, false);  // So the next one comes and is no use alone.
  EXPECT_TRUE(WaitRequests(2));
}

// A guest that sends broken partial trees, again and again.
TEST_F(GuestAccessibilityClientBase, ABrokenPartialTreeAsksForOneSnapshot) {
  Update(1, true);
  ASSERT_TRUE(handler_->WaitUpdates(1));
  int sequence = 1;
  for (int round = 1; round <= 5; ++round) {
    SCOPED_TRACE(round);
    PartialUpdate(++sequence, "");  // A good one.
    ASSERT_TRUE(handler_->WaitUpdates(2 * round));
    PartialUpdate(++sequence, "99");
    ASSERT_TRUE(WaitRequests(round));
    PartialUpdate(++sequence, "99"); PartialUpdate(++sequence, "");  // They were on their way.
    Update(++sequence, true);
    Complete(ProviderResult::kOk);
    auto healed = handler_->WaitUpdates(2 * round + 1); ASSERT_TRUE(healed);
    EXPECT_TRUE(healed->GetBool("snapshot"));
    EXPECT_EQ(requests(), round);
  }
  EXPECT_EQ(handler_->updates(), 11); EXPECT_EQ(handler_->unavailable(), 0);
}

TEST_F(GuestAccessibilityClientBase, AnAppThatDoesNotAskGetsWholeTrees) {
  Update(1, true);
  ASSERT_TRUE(handler_->WaitUpdates(1));
  PartialUpdate(2, "");
  auto update = handler_->WaitUpdates(2); ASSERT_TRUE(update);
  auto tree = update->GetList("trees")->GetDictionary(0);
  for (const char* field : {"partial", "removed_nodes", "moved"}) EXPECT_FALSE(tree->HasKey(field)) << field;
  EXPECT_EQ(1u, tree->GetList("nodes")->GetSize());
  EXPECT_EQ(1, handler_->asked_);
}
TEST_F(GuestAccessibilityClientOfChanges, GetsPartialTreesAlsoWhenItIsSlow) {
  Update(1, true);
  auto update = handler_->WaitUpdates(1); ASSERT_TRUE(update);
  EXPECT_FALSE(update->GetList("trees")->GetDictionary(0)->HasKey("partial"));
  handler_->Hold(true);
  PartialUpdate(2, "");
  ASSERT_TRUE(update = handler_->WaitUpdates(2));
  EXPECT_TRUE(update->GetList("trees")->GetDictionary(0)->GetBool("partial"));
  PartialUpdate(3, ""); PartialUpdate(4, "");
  ASSERT_TRUE(WaitCalls({"start", "taken 1", "taken 2", "taken 3", "taken 4"}));
  handler_->Hold(false);
  ASSERT_TRUE(update = handler_->WaitUpdates(3));
  EXPECT_FALSE(update->GetBool("snapshot"));
  EXPECT_EQ("1", update->GetString("coalesced_updates").ToString());
  EXPECT_TRUE(update->GetList("trees")->GetDictionary(0)->GetBool("partial"));
  EXPECT_FALSE(client_->Start(handler_));  // Refused, and so not asked again.
  EXPECT_EQ(1, handler_->asked_);
}

TEST_F(GuestAccessibilityClientBase, APauseIsNoFailureOfTheRecovery) {
  EXPECT_FALSE(MakeClient({})->Pause());  // Not started.
  Update(1, true);
  ASSERT_TRUE(handler_->WaitUpdates(1));
  ASSERT_TRUE(client_->Pause());
  Part("2", "4", "0", "oops");  // It was on its way.
  ASSERT_TRUE(WaitRequests(1));
  EXPECT_EQ(Act(), 5u) << "the guest still knows the element";
  Complete(ProviderResult::kOk, kPausedReply);
  EXPECT_EQ(Act(), 5u);
  ASSERT_TRUE(client_->Resume());
  EXPECT_EQ(Act(), 0u) << "nothing is known until the snapshot comes";
  Update(3, true);
  ASSERT_TRUE(handler_->WaitUpdates(2));
  EXPECT_EQ(Act(), 5u);
  EXPECT_TRUE(WaitCalls({"start", "taken 1", "pause", "resume", "taken 3"}));
  EXPECT_EQ(handler_->unavailable(), 0); EXPECT_EQ(requests(), 1);
}

TEST_P(GuestAccessibilityClient, RejectedResyncResponseNotifiesActualHandlerAfterReply) {
  // Enter the real adapter's automatic recovery path, then inject its response
  // through the same ordered extension sink used by the session client.
  sink_->Event(owner_, "update-part", "malformed initial update");
  ASSERT_TRUE(WaitRequests(1));
  if (GetParam() == "MalformedMultipart") {
    Part("2", "4", "1", "bad");
  } else if (GetParam() == "IncompleteMultipart") {
    Part("2", "4", "0", "{");
  } else if (GetParam() == "MalformedJson") {
    Part("2", "4", "0", "oops");
  } else {
    const std::string json = R"({"sequence":"3"})";
    Part("2", std::to_string(json.size()), "0", json);
  }
  EXPECT_EQ(handler_->unavailable(), 0);
  Complete(ProviderResult::kOk);
  EXPECT_TRUE(handler_->WaitUnavailable());
  EXPECT_TRUE(WaitCalls({"start", "taken 0"}));
  EXPECT_EQ(handler_->unavailable(), 1); EXPECT_EQ(handler_->updates(), 0);
  EXPECT_EQ(requests(), 1);
}

INSTANTIATE_TEST_SUITE_P(TransportValidation, GuestAccessibilityClient,
    testing::Values("MalformedMultipart", "IncompleteMultipart", "MalformedJson", "SequenceMismatch"),
    [](const testing::TestParamInfo<std::string>& info) { return info.param; });
}  // namespace
}  // namespace alloy::guest::accessibility
