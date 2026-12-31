// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/devtools_client.h"

#include <condition_variable>
#include <deque>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "base/strings/string_util.h"
#include "brave/alloy/guest/devtools/chunker.h"
#include "brave/alloy/guest/devtools/wire.h"
#include "brave/alloy/thread_name.h"

namespace alloy::guest::devtools {

// One attachment: its commands to the guest, and its handler's own sequence.
class ClientState final : public ExtensionSink,
                          public std::enable_shared_from_this<ClientState> {
 public:
  ClientState(uint64_t attachment,
              ExtensionEndpoint endpoint,
              std::shared_ptr<ClientState> previous)
      : attachment_(attachment),
        endpoint_(std::move(endpoint)),
        previous_(std::move(previous)) {}

  bool Start(CefRefPtr<AlloyGuestDevToolsHandler> handler) {
    std::lock_guard send(send_mutex_);
    {
      std::lock_guard lock(mutex_);
      if (!handler || started_ || retired_) {
        return false;
      }
      started_ = true;
      handler_ = std::move(handler);
    }
    if (!endpoint_.attach(Feature::kDevTools, shared_from_this())) {
      std::lock_guard lock(mutex_);
      retired_ = closed_ = done_ = true;
      handler_ = nullptr;
      previous_.reset();
      return false;
    }
    std::thread([self = shared_from_this()] { self->Run(); }).detach();
    // The handler is bound from here on: a view that closes in this moment
    // still ends with OnClosed.
    if (!CallGuest(kAttachOperation, PackAttachment(attachment_))) {
      Retire();
    }
    return true;
  }

  bool SendMessage(const void* message, size_t size) {
    if (!message || !size || size > kMaxCdpMessageSize) {
      return false;
    }
    const std::string_view text(static_cast<const char*>(message), size);
    if (!base::IsStringUTF8AllowingNoncharacters(text)) {
      return false;
    }
    // Keeps one message's parts together, ahead of a later Stop.
    std::lock_guard send(send_mutex_);
    if (!Live()) {
      return false;
    }
    const auto parts = PackMessage(attachment_, next_sequence_, text);
    if (!parts) {
      return false;
    }
    ++next_sequence_;
    for (const auto& part : *parts) {
      if (!CallGuest(kSendPartOperation, part)) {
        return false;  // The view closed; its sink is retiring.
      }
    }
    return true;
  }

  void Stop() {
    std::lock_guard send(send_mutex_);
    if (!Live()) {
      return;
    }
    // Queued first: OnClosed may start the next endpoint, whose attach the
    // guest refuses while this one is still attached.
    DetachGuest();
    Retire();
  }

  bool closed() {
    std::lock_guard lock(mutex_);
    return closed_;
  }

  // ExtensionSink:
  void Event(Owner, std::string operation, std::string payload) override {
    if (operation == kDetachedEvent) {
      const auto attachment = UnpackAttachment(payload);
      if (!attachment || *attachment >= attachment_) {
        Fail();
      }
      return;
    }
    auto part = operation == kMessagePartEvent ? UnpackMessagePart(payload)
                                               : std::nullopt;
    if (part && part->attachment < attachment_) {
      return;  // Still in flight for an endpoint that stopped earlier.
    }
    if (!part || part->attachment != attachment_) {
      Fail();
      return;
    }
    std::lock_guard lock(mutex_);
    if (retired_) {
      return;
    }
    std::string message;
    switch (incoming_.Push(part->chunk, &message)) {
      case CdpReassembler::Status::kNeedMore:
        return;
      case CdpReassembler::Status::kInvalid:
        FailLocked();
        return;
      case CdpReassembler::Status::kComplete:
        messages_.push_back(std::move(message));
        cv_.notify_all();
    }
  }
  void Resource(stream::Resource) override { Fail(); }
  void OwnerChanged(Owner) override {}  // Bound to the view, not a document.
  void ViewRetired(uint64_t) override {}
  void Retire() override {
    std::lock_guard lock(mutex_);
    RetireLocked();
  }
  void ViewEnded(ViewEnd end) override {
    if (end == ViewEnd::kDisconnected) {
      Fail();
    } else {
      Retire();
    }
  }
  void Wait() override {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return done_; });
  }
  // An app may start the next endpoint from inside this one's OnClosed, while
  // the finished one still holds the view's slot.
  bool Replaces(const ExtensionSink* attached) override {
    return previous_ && attached == previous_.get() && previous_->closed();
  }

 private:
  bool Live() {
    std::lock_guard lock(mutex_);
    return started_ && !retired_;
  }

  bool CallGuest(const char* operation, std::string payload) {
    std::weak_ptr<ClientState> weak = weak_from_this();
    return endpoint_.call(
        Feature::kDevTools, operation, std::move(payload),
        [weak](ProviderResult result, uint64_t, std::string) {
          // A cancelled call belongs to a view that is closing by itself.
          if (result != ProviderResult::kOk &&
              result != ProviderResult::kCancelled) {
            if (auto state = weak.lock()) {
              state->Fail();
            }
          }
        });
  }

  // Nothing is left to report to: a refused detach means it already ended.
  void DetachGuest() {
    endpoint_.call(Feature::kDevTools, kDetachOperation,
                   PackAttachment(attachment_),
                   [](ProviderResult, uint64_t, std::string) {});
  }

  void Fail() {
    std::lock_guard lock(mutex_);
    FailLocked();
  }
  void FailLocked() {
    if (!retired_) {
      unavailable_ = true;
      RetireLocked();
    }
  }
  void RetireLocked() {
    retired_ = true;
    incoming_.Reset();
    messages_.clear();
    cv_.notify_all();
  }

  void Run() {
    ALLOY_NAME_THIS_THREAD("AlloyDevTools");
    // The callbacks of the endpoint this one replaced come first. Whoever
    // waits for this endpoint thereby waits for that one too.
    if (auto previous = std::move(previous_)) {
      previous->Wait();
    }
    for (;;) {
      std::string message;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return retired_ || !messages_.empty(); });
        if (retired_) {
          break;
        }
        message = std::move(messages_.front());
        messages_.pop_front();
      }
      handler_->OnMessage(message.data(), message.size());
    }
    bool unavailable = false;
    {
      std::lock_guard lock(mutex_);
      unavailable = unavailable_;
    }
    if (unavailable) {
      // The guest may still hold a session this side has given up on.
      DetachGuest();
      handler_->OnUnavailable();
    }
    {
      std::lock_guard lock(mutex_);
      closed_ = true;
    }
    handler_->OnClosed();
    handler_ = nullptr;
    if (endpoint_.detach) {
      endpoint_.detach(Feature::kDevTools, this);
    }
    std::lock_guard lock(mutex_);
    done_ = true;
    cv_.notify_all();
  }

  const uint64_t attachment_;
  const ExtensionEndpoint endpoint_;
  std::shared_ptr<ClientState> previous_;
  // Orders outgoing calls. Taken before |mutex_|, never inside it.
  std::mutex send_mutex_;
  uint64_t next_sequence_ = 1;
  std::mutex mutex_;
  std::condition_variable cv_;
  CdpReassembler incoming_;
  std::deque<std::string> messages_;
  bool started_ = false;
  bool retired_ = false;
  bool unavailable_ = false;
  bool closed_ = false;
  bool done_ = false;
  CefRefPtr<AlloyGuestDevToolsHandler> handler_;
};

namespace {

class Client final : public AlloyGuestDevTools {
 public:
  explicit Client(std::shared_ptr<ClientState> state)
      : state_(std::move(state)) {}
  bool Start(CefRefPtr<AlloyGuestDevToolsHandler> handler) override {
    return state_->Start(std::move(handler));
  }
  bool SendMessage(const void* message, size_t message_size) override {
    return state_->SendMessage(message, message_size);
  }
  void Stop() override { state_->Stop(); }

 private:
  const std::shared_ptr<ClientState> state_;
  IMPLEMENT_REFCOUNTING(Client);
};

}  // namespace

Endpoints::Endpoints() = default;
Endpoints::~Endpoints() = default;

CefRefPtr<AlloyGuestDevTools> Endpoints::Get(const Connect& connect) {
  std::lock_guard lock(mutex_);
  auto endpoint = connect();
  if (!endpoint) {
    return nullptr;
  }
  if (current_ && !state_->closed()) {
    return current_;
  }
  state_ = std::make_shared<ClientState>(next_attachment_++,
                                         std::move(*endpoint), state_);
  current_ = new Client(state_);
  return current_;
}

}  // namespace alloy::guest::devtools
