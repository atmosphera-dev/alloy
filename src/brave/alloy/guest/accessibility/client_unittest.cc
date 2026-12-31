// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/accessibility_client.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <utility>

#include "brave/alloy/guest/stream/input.h"
#include "cef/include/cef_api_hash.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::accessibility {
namespace {
class Handler final : public AlloyGuestAccessibilityHandler {
 public:
  void OnUpdate(CefRefPtr<CefDictionaryValue> update) override {
    std::lock_guard lock(mutex_); ++updates_; last_ = update; cv_.notify_all();
  }
  void OnUnavailable() override {
    std::lock_guard lock(mutex_); ++unavailable_; cv_.notify_all();
  }
  void OnClosed() override {}
  bool WaitUnavailable() {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5), [this] { return unavailable_ != 0; });
  }
  CefRefPtr<CefDictionaryValue> WaitUpdates(int count) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::seconds(5), [&] { return updates_ >= count; }) ? last_ : nullptr;
  }
  int unavailable() { std::lock_guard lock(mutex_); return unavailable_; }
  int updates() { std::lock_guard lock(mutex_); return updates_; }
 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  int unavailable_ = 0, updates_ = 0;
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
    endpoint.call = [](Feature, std::string operation, std::string, ExtensionCompletion) {
      EXPECT_EQ(operation, "start"); return true;
    };
    endpoint.owned_call = [this](Feature feature, Owner owner, std::string operation,
                                std::string, ExtensionCompletion completion) {
      EXPECT_EQ(feature, Feature::kAccessibility); EXPECT_EQ(owner, owner_);
      EXPECT_EQ(operation, "resync"); ++requests_; complete_ = std::move(completion); return true;
    };
    client_ = MakeClient(std::move(endpoint)); handler_ = new Handler;
    ASSERT_TRUE(client_->Start(handler_));
  }
  void TearDown() override {
    if (sink_) { sink_->Retire(); sink_->Wait(); }
  }
  void Part(const std::string& sequence, const std::string& total,
            const std::string& offset, const std::string& content) {
    std::string packed;
    ASSERT_TRUE(PackFields({sequence, total, offset, content}, &packed));
    sink_->Event(owner_, "update-part", std::move(packed));
  }
  // An update that the model takes, sent as the guest does.
  std::string Update(int sequence, bool snapshot, const std::string& attributes = "{}") {
    const std::string json = R"({"sequence":")" + std::to_string(sequence) + R"(","snapshot":)" +
        (snapshot ? "true" : "false") + R"(,"document":"1","geometry":"1","capture_us":"7","scale":1.0,)"
        R"("root_tree":"t","view_focused":true,"events":[],"removed":[],"trees":[{"id":"t","generation":"1",)"
        R"("parent":"","focused_tree":"","root":1,"focus":0,"loaded":true,"nodes":[{"id":1,"generation":"1",)"
        R"("role":"button","name":"n\u00e9 \ud83d\ude00","value":"","description":"","child_tree":"","ignored":false,)"
        R"("bounds_available":true,"bounds":[0.0,1.5,40.0,2.0],"children":[],"states":[],"actions":["focus"],)"
        R"("attributes":)" + attributes + "}]}]}";
    Part(std::to_string(sequence), std::to_string(json.size()), "0", json);
    return json;
  }
  const Owner owner_{1, 1, 1, 1};
  CefRefPtr<AlloyGuestAccessibility> client_;
  CefRefPtr<Handler> handler_;
  std::shared_ptr<ExtensionSink> sink_;
  ExtensionCompletion complete_;
  int requests_ = 0;
};

class GuestAccessibilityClient : public GuestAccessibilityClientBase,
                                 public testing::WithParamInterface<std::string> {};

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

TEST_P(GuestAccessibilityClient, RejectedResyncResponseNotifiesActualHandlerAfterReply) {
  // Enter the real adapter's automatic recovery path, then inject its response
  // through the same ordered extension sink used by the session client.
  sink_->Event(owner_, "update-part", "malformed initial update");
  ASSERT_EQ(requests_, 1); ASSERT_TRUE(complete_);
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
  EXPECT_EQ(requests_, 1); EXPECT_EQ(handler_->unavailable(), 0);
  auto complete = std::move(complete_);
  complete(ProviderResult::kOk, 42, {});
  EXPECT_TRUE(handler_->WaitUnavailable());
  EXPECT_EQ(handler_->unavailable(), 1); EXPECT_EQ(handler_->updates(), 0);
  EXPECT_EQ(requests_, 1);
}

INSTANTIATE_TEST_SUITE_P(TransportValidation, GuestAccessibilityClient,
    testing::Values("MalformedMultipart", "IncompleteMultipart", "MalformedJson", "SequenceMismatch"),
    [](const testing::TestParamInfo<std::string>& info) { return info.param; });
}  // namespace
}  // namespace alloy::guest::accessibility
