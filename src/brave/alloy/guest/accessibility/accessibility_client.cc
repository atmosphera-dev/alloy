// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/accessibility_client.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <optional>
#include <mutex>
#include <thread>
#include "base/json/json_reader.h"
#include "base/strings/string_number_conversions.h"
#include "brave/alloy/guest/accessibility/model.h"
#include "brave/alloy/guest/accessibility/projection.h"
#include "brave/alloy/guest/accessibility/ax_actions.h"
#include "brave/alloy/guest/stream/input.h"
#include "brave/alloy/thread_name.h"
#include "cef/libcef/common/values_impl.h"
namespace alloy::guest::accessibility {
namespace {
// Three threads: the session's delivers events and never waits for a tree. The reader takes
// them in their order, reads and checks updates and holds the model. The app's own sequence
// gets what the model has when the handler is ready for it.
class State final : public ExtensionSink, public std::enable_shared_from_this<State> {
 public:
  explicit State(ExtensionEndpoint endpoint) : endpoint_(std::move(endpoint)) {}
  bool Start(CefRefPtr<AlloyGuestAccessibilityHandler> handler) {
    {
      std::lock_guard lock(mutex_);
      if (!handler || started_ || retired_) return false;
      started_ = true; handler_ = std::move(handler);
    }
    if (!endpoint_.attach(Feature::kAccessibility, shared_from_this())) {
      std::lock_guard lock(mutex_);
      retired_ = done_ = true; handler_ = nullptr; return false;
    }
    std::thread([self = shared_from_this()] { self->Run(); }).detach();
    if (!Call("start")) { Retire(); return false; }
    return true;
  }
  bool Call(std::string operation) {
    {
      std::lock_guard lock(mutex_);
      if (!started_ || retired_) return false;
    }
    std::weak_ptr<State> weak = shared_from_this();
    return endpoint_.call(Feature::kAccessibility, std::move(operation), {},
        [weak](ProviderResult result, uint64_t, std::string) {
      if (result != ProviderResult::kOk && result != ProviderResult::kCancelled)
        if (auto state = weak.lock()) state->Unavailable();
    });
  }
  // The order of these calls is the order in which the guest gets them.
  bool SetPaused(bool paused) {
    std::lock_guard order(pause_order_);
    if (!Call(paused ? "pause" : "resume")) return false;
    std::lock_guard lock(mutex_);
    paused_ = paused; return true;
  }
  uint64_t Send(const CefString& source, uint64_t document, uint64_t geometry,
                const CefString& tree, uint64_t tree_generation, int node,
                uint64_t node_generation, const CefString& action,
                const CefString& value, int anchor, int focus, uint64_t capture) {
    const std::string kind = action.ToString();
    if (source.empty() || !geometry || tree.empty() || !tree_generation || node == 0 || !node_generation ||
        !IsActionKind(kind) ||
        !stream::ValidUtf16(value) || (kind == "selection" && (anchor < 0 || focus < 0))) return 0;
    auto details = CefDictionaryValue::Create();
    details->SetString("tree", tree); details->SetString("tree_generation", std::to_string(tree_generation));
    details->SetInt("node", node); details->SetString("node_generation", std::to_string(node_generation));
    details->SetString("action", action); details->SetString("value", value);
    details->SetInt("anchor", anchor); details->SetInt("focus", focus);
    stream::InteractionData input{0, document, geometry, 0, capture, 0,
        source.ToString(), "ax", {}, stream::WriteDetails(details)};
    std::lock_guard lock(mutex_);
    // While paused nothing comes that could make the model ready again. The guest has the
    // trees and decides.
    if (!started_ || retired_ || !owner_ || (!known_ && !paused_)) return 0;
    Owner original = *owner_; original.document = document;
    return endpoint_.interact(Feature::kAccessibility, original, "action", std::move(input));
  }
  void Event(Owner owner, std::string operation, std::string payload) override {
    if (operation != "update-part") { Unavailable(); return; }
    std::vector<std::string> fields;
    uint64_t sequence = 0, total = 0, offset = 0;
    bool invalid = !UnpackFields(payload, 4, &fields) ||
        !ParseUnsigned(fields[0], &sequence) || !sequence ||
        !ParseUnsigned(fields[1], &total) || !total ||
        !ParseUnsigned(fields[2], &offset);
    UpdateParts::Result assembled = UpdateParts::Result::kResync;
    {
      std::lock_guard lock(mutex_);
      if (retired_ || owner != owner_) return;
      if (!invalid) assembled = parts_.Add(sequence, total, offset, fields[3], &payload);
      if (assembled == UpdateParts::Result::kResync) { parts_.Clear(); }
    }
    if (assembled == UpdateParts::Result::kPending) return;
    if (assembled == UpdateParts::Result::kResync) { Later([this] { RequestResync(); }); return; }
    // std::function copies, a tree should not.
    Later([this, payload = std::make_shared<const std::string>(std::move(payload)), sequence] {
      ReadUpdate(*payload, sequence);
    });
  }
  void Resource(stream::Resource) override { Unavailable(); }
  void OwnerChanged(Owner owner) override {
    {
      std::lock_guard lock(mutex_);
      if (retired_ || !Projection::Follows(owner_, owner)) return;
      // Whatever still waits belongs to the one before.
      owner_ = owner; known_ = false; parts_.Clear(); work_.clear();
    }
    Later([this, owner] {
      recovery_.reset();
      std::lock_guard lock(model_mutex_);
      projection_.SetOwner(owner);
      Learned();
    });
  }
  void ViewRetired(uint64_t) override {}
  void Retire() override {
    std::lock_guard lock(mutex_);
    retired_ = true; known_ = false; parts_.Clear(); work_.clear();
    work_ready_.notify_all(); Wake();
  }
  void Wait() override {
    std::unique_lock lock(mutex_); ended_.wait(lock, [this] { return done_; });
  }
 private:
  // ---- The session's thread, or that of a reply.
  void Later(std::function<void()> work) {
    std::lock_guard lock(mutex_);
    if (retired_) return;
    work_.push_back(std::move(work)); work_ready_.notify_one();
  }
  // Parts are collected on this side. What comes after the failure is not touched by it,
  // however late the reader is.
  void Unavailable() {
    { std::lock_guard lock(mutex_); parts_.Clear(); }
    Later([this] { Fail(); });
  }
  // ---- The reader.
  void Read() {
    ALLOY_NAME_THIS_THREAD("AlloyAccessRead");
    for (;;) {
      std::function<void()> work;
      {
        std::unique_lock lock(mutex_);
        work_ready_.wait(lock, [this] { return retired_ || !work_.empty(); });
        if (retired_) return;
        work = std::move(work_.front()); work_.pop_front();
      }
      work();
      Wake();
    }
  }
  // After each change of the model, before anybody else can use it: the app may act on an
  // element as soon as it hears of it.
  void Learned() {
    std::lock_guard lock(mutex_);
    known_ = projection_.ready() && projection_.owner() == owner_;
  }
  bool Current(const Owner& owner) {
    std::lock_guard lock(mutex_);
    return !retired_ && owner_ == owner;
  }
  void ReadUpdate(const std::string& payload, uint64_t sequence) {
    auto data = base::JSONReader::ReadDict(payload, base::JSON_PARSE_RFC);
    uint64_t declared_sequence = 0;
    const auto* declared = data ? data->FindString("sequence") : nullptr;
    if (!declared || !ParseUnsigned(*declared, &declared_sequence) || sequence != declared_sequence) {
      RequestResync(); return;
    }
    Projection::Result result;
    {
      std::lock_guard lock(model_mutex_);
      result = projection_.Adopt(std::move(*data));
      Learned();
    }
    if (result == Projection::Result::kUnavailable) recovery_.reset();
    // A slow handler does not hold the guest up: the model has the update now, and what comes
    // before the handler is ready joins there. After a resync the snapshot counts instead.
    if (result == Projection::Result::kResync) SendResync();
    else Taken(sequence);
  }
  void RequestResync() {
    {
      std::lock_guard lock(model_mutex_);
      const bool asked = projection_.RequestResync();
      Learned();
      if (!asked) return;
    }
    SendResync();
  }
  // Zero: nothing is on its way any more, whatever became of it.
  void Taken(uint64_t sequence) {
    endpoint_.call(Feature::kAccessibility, "taken", std::to_string(sequence),
                   [](ProviderResult, uint64_t, std::string) {});
  }
  struct Recovery {};
  void SendResync() {
    Owner owner;
    {
      std::lock_guard lock(model_mutex_);
      if (!projection_.owner()) return;
      owner = *projection_.owner();
    }
    if (!Current(owner)) return;
    auto recovery = std::make_shared<Recovery>();
    recovery_ = recovery;
    std::weak_ptr<State> weak = shared_from_this();
    // The guest orders its complete snapshot before this reply, and the reader keeps that order.
    auto complete = [weak, recovery, owner](ProviderResult result, uint64_t, std::string value) {
      auto state = weak.lock();
      if (!state) return;
      {
        // All parts of the snapshot came before this. The rest of one is no use.
        std::lock_guard lock(state->mutex_);
        if (state->owner_ == owner) state->parts_.Clear();
      }
      state->Later([state = state.get(), recovery, result, value = std::move(value)] {
        state->CompleteResync(recovery, result, value);
      });
    };
    if (!endpoint_.owned_call || !endpoint_.owned_call(Feature::kAccessibility, owner,
        "resync", {}, complete)) complete(ProviderResult::kUnavailable, 0, {});
  }
  void CompleteResync(const std::shared_ptr<Recovery>& recovery, ProviderResult result,
                      const std::string& value) {
    if (recovery_ != recovery) return;
    recovery_.reset();
    {
      std::lock_guard lock(model_mutex_);
      if (result == ProviderResult::kOk && value == kPausedReply) { projection_.PostponeResync(); return; }
      // An unready model here means assembly/JSON/sequence validation rejected
      // that response, not a reason to wait forever on a latched request.
      if (result == ProviderResult::kOk && projection_.CompleteResync()) return;
    }
    Fail();
    // The guest waits for word of a snapshot that nobody could read. Its next update asks
    // for another one.
    Taken(0);
  }
  void Fail() {
    recovery_.reset();
    std::lock_guard lock(model_mutex_); projection_.Fail(); Learned();
  }
  // ---- The app's sequence.
  void Wake() {
    std::lock_guard lock(delivery_mutex_);
    delivery_due_ = true; delivery_ready_.notify_one();
  }
  void Run() {
    ALLOY_NAME_THIS_THREAD("AlloyAccess");
    std::thread reader([this] { Read(); });
    for (bool more = false;;) {
      if (!more) {
        std::unique_lock lock(delivery_mutex_);
        delivery_ready_.wait(lock, [this] { return std::exchange(delivery_due_, false); });
      }
      { std::lock_guard lock(mutex_); if (retired_) break; }
      std::optional<base::DictValue> delivery;
      std::optional<Owner> owner;
      bool unavailable = false;
      {
        std::lock_guard lock(model_mutex_);
        owner = projection_.owner();
        unavailable = projection_.TakeUnavailable();
        if (!unavailable) delivery = projection_.Take();
      }
      more = unavailable || delivery;
      if (unavailable) handler_->OnUnavailable();
      else if (delivery && owner && Current(*owner)) {
        // The app gets the only copy, and may change it.
        CefRefPtr<CefDictionaryValue> update =
            new CefDictionaryValueImpl(std::move(*delivery), /*read_only=*/false);
        handler_->OnUpdate(update);
      }
    }
    reader.join();
    { std::lock_guard lock(model_mutex_); projection_.Clear(); }  // The app may keep the endpoint.
    handler_->OnClosed(); handler_ = nullptr;
    std::lock_guard lock(mutex_); done_ = true; ended_.notify_all();
  }
  const ExtensionEndpoint endpoint_;
  std::mutex pause_order_;  // Taken before |mutex_|.
  std::mutex mutex_;        // Held for moments only: the session's thread takes it.
  std::condition_variable work_ready_, ended_;
  std::deque<std::function<void()>> work_;
  UpdateParts parts_;
  std::optional<Owner> owner_;
  bool known_ = false;  // The model has the trees of |owner_|.
  bool started_ = false, retired_ = false, done_ = false, paused_ = false;
  std::mutex model_mutex_;  // Held while a tree is checked or copied. Taken before |mutex_|.
  Projection projection_;
  std::mutex delivery_mutex_;
  std::condition_variable delivery_ready_;
  bool delivery_due_ = false;
  std::shared_ptr<Recovery> recovery_;  // Used by the reader only.
  CefRefPtr<AlloyGuestAccessibilityHandler> handler_;
};
class Client final : public AlloyGuestAccessibility {
 public:
  explicit Client(ExtensionEndpoint endpoint) : state_(std::make_shared<State>(std::move(endpoint))) {}
  bool Start(CefRefPtr<AlloyGuestAccessibilityHandler> handler) override { return state_->Start(std::move(handler)); }
  bool Resync() override { return state_->Call("resync"); }
  bool Pause() override { return state_->SetPaused(true); }
  bool Resume() override { return state_->SetPaused(false); }
  uint64_t SendAction(const CefString& source, uint64_t document, uint64_t geometry,
      const CefString& tree, uint64_t tree_generation, int node, uint64_t node_generation,
      const CefString& action, const CefString& value, int anchor, int focus, uint64_t capture) override {
    return state_->Send(source, document, geometry, tree, tree_generation, node,
                        node_generation, action, value, anchor, focus, capture);
  }
 private:
  const std::shared_ptr<State> state_;
  IMPLEMENT_REFCOUNTING(Client);
};
}
CefRefPtr<AlloyGuestAccessibility> MakeClient(ExtensionEndpoint endpoint) {
  return new Client(std::move(endpoint));
}
}  // namespace alloy::guest::accessibility
