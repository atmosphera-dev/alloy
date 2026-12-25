// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/devtools_client.h"

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "brave/alloy/guest/devtools/wire.h"
#include "cef/include/cef_api_hash.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::devtools {
namespace {

// Records callbacks in order. A test waits for a count, never for a time.
class Handler final : public AlloyGuestDevToolsHandler {
 public:
  void OnMessage(const void* message, size_t size) override {
    Record("message:" + std::string(static_cast<const char*>(message), size));
  }
  void OnUnavailable() override { Record("unavailable"); }
  void OnClosed() override {
    if (on_closed) {
      on_closed();
    }
    Record("closed");
  }
  std::vector<std::string> WaitFor(size_t count) {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [&] { return seen_.size() >= count; });
    return seen_;
  }
  std::vector<std::string> seen() {
    std::lock_guard lock(mutex_);
    return seen_;
  }
  std::function<void()> on_closed;

 private:
  void Record(std::string value) {
    std::lock_guard lock(mutex_);
    seen_.push_back(std::move(value));
    cv_.notify_all();
  }
  std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<std::string> seen_;
  IMPLEMENT_REFCOUNTING(Handler);
};

using Seen = std::vector<std::string>;

// Stands in for the session: one view's slot, and the calls it was given.
class GuestDevToolsClient : public testing::Test {
 protected:
  struct Call {
    std::string operation;
    std::string payload;
    ExtensionCompletion complete;
  };

  void SetUp() override {
    ASSERT_NE(cef_api_hash(CEF_API_VERSION, 0), nullptr);
  }
  void TearDown() override {
    std::vector<std::shared_ptr<ExtensionSink>> sinks;
    {
      std::lock_guard lock(mutex_);
      for (auto& [key, sink] : sinks_) {
        sinks.push_back(sink);
      }
    }
    for (auto& sink : sinks) {
      sink->Retire();
      sink->Wait();
    }
  }
  CefRefPtr<AlloyGuestDevTools> Get() {
    return endpoints_->Get([this]() -> std::optional<ExtensionEndpoint> {
      if (view_closed_) {
        return std::nullopt;
      }
      ExtensionEndpoint endpoint;
      endpoint.attach = [this](Feature feature,
                               std::shared_ptr<ExtensionSink> sink) {
        std::lock_guard lock(mutex_);
        return !view_closed_ && AttachExtensionSink(sinks_, 1, feature, sink);
      };
      endpoint.detach = [this](Feature feature, const ExtensionSink* sink) {
        std::lock_guard lock(mutex_);
        DetachExtensionSink(sinks_, 1, feature, sink);
      };
      endpoint.call = [this](Feature feature, std::string operation,
                             std::string payload,
                             ExtensionCompletion complete) {
        EXPECT_EQ(Feature::kDevTools, feature);
        if (operation == kDetachOperation && on_detach_) {
          std::exchange(on_detach_, nullptr)();
        }
        std::lock_guard lock(mutex_);
        if (view_closed_) {
          return false;
        }
        calls_.push_back(
            {std::move(operation), std::move(payload), std::move(complete)});
        return true;
      };
      return endpoint;
    });
  }
  std::shared_ptr<ExtensionSink> Sink() {
    std::lock_guard lock(mutex_);
    auto found = sinks_.find({1, Feature::kDevTools});
    return found == sinks_.end() ? nullptr : found->second;
  }
  Seen Operations() {
    std::lock_guard lock(mutex_);
    Seen operations;
    for (const auto& call : calls_) {
      operations.push_back(call.operation);
    }
    return operations;
  }
  static void Deliver(ExtensionSink& sink, uint64_t attachment,
                      uint64_t sequence, const std::string& message) {
    const auto parts = PackMessage(attachment, sequence, message);
    ASSERT_TRUE(parts);
    for (const auto& part : *parts) {
      sink.Event({1, 1, 1, 1}, kMessagePartEvent, part);
    }
  }
  static bool Send(CefRefPtr<AlloyGuestDevTools> devtools,
                   const std::string& message) {
    return devtools->SendMessage(message.data(), message.size());
  }

  std::mutex mutex_;
  bool view_closed_ = false;
  ExtensionSinks sinks_;
  std::vector<Call> calls_;
  // Runs once, just before the first detach is queued.
  std::function<void()> on_detach_;
  std::optional<Endpoints> endpoints_{std::in_place};
};

TEST_F(GuestDevToolsClient, MessagesReachTheHandlerInOrder) {
  auto devtools = Get();
  EXPECT_EQ(devtools, Get());
  CefRefPtr<Handler> handler = new Handler;
  ASSERT_TRUE(devtools->Start(handler));
  EXPECT_FALSE(devtools->Start(new Handler));
  const std::string large(2 * kDefaultCdpChunkSize + 1, 'x');
  Deliver(*Sink(), 1, 1, "first");
  Deliver(*Sink(), 1, 2, large);
  // Navigation replaces the document owner, not this channel.
  Sink()->OwnerChanged({1, 2, 2, 2});
  Deliver(*Sink(), 1, 3, "third");
  EXPECT_EQ((Seen{"message:first", "message:" + large, "message:third"}),
            handler->WaitFor(3));
}

TEST_F(GuestDevToolsClient, SendValidatesAndSplitsCommands) {
  auto devtools = Get();
  EXPECT_FALSE(Send(devtools, "{}"));  // Not started.
  ASSERT_TRUE(devtools->Start(new Handler));
  EXPECT_FALSE(devtools->SendMessage(nullptr, 2));
  EXPECT_FALSE(Send(devtools, ""));
  EXPECT_FALSE(Send(devtools, "{\"id\":\xff}"));
  EXPECT_FALSE(Send(devtools, std::string(kMaxCdpMessageSize + 1, ' ')));
  EXPECT_EQ((Seen{kAttachOperation}), Operations());

  const std::string large(kDefaultCdpChunkSize + 1, ' ');
  EXPECT_TRUE(Send(devtools, large));
  EXPECT_TRUE(Send(devtools, "{}"));
  EXPECT_EQ((Seen{kAttachOperation, kSendPartOperation, kSendPartOperation,
                  kSendPartOperation}),
            Operations());
  CdpReassembler reassembler;
  std::string command;
  ASSERT_EQ(CdpReassembler::Status::kNeedMore,
            reassembler.Push(UnpackMessagePart(calls_[1].payload)->chunk, &command));
  ASSERT_EQ(CdpReassembler::Status::kComplete,
            reassembler.Push(UnpackMessagePart(calls_[2].payload)->chunk, &command));
  EXPECT_EQ(large, command);
  ASSERT_EQ(CdpReassembler::Status::kComplete,
            reassembler.Push(UnpackMessagePart(calls_[3].payload)->chunk, &command));
  EXPECT_EQ("{}", command);
}

TEST_F(GuestDevToolsClient, StopEndsOnceAndTheNextEndpointStartsClean) {
  auto first = Get();
  CefRefPtr<Handler> old_handler = new Handler;
  first->Stop();  // Nothing started yet.
  ASSERT_TRUE(first->Start(old_handler));
  auto old_sink = Sink();
  first->Stop();
  first->Stop();
  EXPECT_FALSE(Send(first, "{}"));
  Deliver(*old_sink, 1, 1, "too late");
  EXPECT_EQ((Seen{"closed"}), old_handler->WaitFor(1));
  old_sink->Wait();
  EXPECT_EQ((Seen{kAttachOperation, kDetachOperation}), Operations());

  auto second = Get();
  ASSERT_NE(first, second);
  CefRefPtr<Handler> handler = new Handler;
  ASSERT_TRUE(second->Start(handler));
  EXPECT_FALSE(first->Start(new Handler));
  // Parts the guest sent before it saw the detach arrive only now.
  Deliver(*Sink(), 1, 9, "stale");
  Sink()->Event({}, kDetachedEvent, PackAttachment(1));
  Deliver(*Sink(), 2, 1, "fresh");
  EXPECT_EQ((Seen{"message:fresh"}), handler->WaitFor(1));
  EXPECT_EQ((Seen{"closed"}), old_handler->seen());
}

TEST_F(GuestDevToolsClient, RestartInsideOnClosedFollowsTheFinishedEndpoint) {
  CefRefPtr<Handler> first = new Handler;
  CefRefPtr<Handler> second = new Handler;
  bool restarted = false;
  size_t delivered_early = 0;
  first->on_closed = [&] {
    auto next = Get();
    restarted = next && next->Start(second);
    Deliver(*Sink(), 2, 1, "next");
    delivered_early = second->seen().size();
  };
  auto devtools = Get();
  ASSERT_TRUE(devtools->Start(first));
  devtools->Stop();
  EXPECT_EQ((Seen{"message:next"}), second->WaitFor(1));
  EXPECT_TRUE(restarted);
  EXPECT_EQ(0u, delivered_early);
  EXPECT_EQ((Seen{"closed"}), first->seen());
  // The guest serves calls in order and admits one attachment at a time.
  EXPECT_EQ((Seen{kAttachOperation, kDetachOperation, kAttachOperation}),
            Operations());
}

TEST_F(GuestDevToolsClient, StopQueuesTheDetachBeforeTheChannelRetires) {
  CefRefPtr<Handler> handler = new Handler;
  auto devtools = Get();
  ASSERT_TRUE(devtools->Start(handler));
  auto sink = Sink();
  // Only a channel that hasn't retired reports a malformed event. If it had,
  // its OnClosed could already start an endpoint ahead of this detach.
  on_detach_ = [&] { sink->Event({}, "unknown", ""); };
  devtools->Stop();
  sink->Wait();
  EXPECT_EQ((Seen{"unavailable", "closed"}), handler->seen());
}

TEST_F(GuestDevToolsClient, MalformedGuestDataEndsTheChannel) {
  std::string wrong_offset;
  ASSERT_TRUE(PackMessagePart({1, {1, 4, 1, "bad"}}, &wrong_offset));
  std::string future;
  ASSERT_TRUE(PackMessagePart({9, {1, 1, 0, "x"}}, &future));
  const std::vector<std::pair<std::string, std::string>> cases = {
      {kMessagePartEvent, "not a part"},
      {kMessagePartEvent, wrong_offset},
      {kMessagePartEvent, future},
      {kDetachedEvent, "zero"},
      {"unknown", ""},
  };
  for (const auto& [operation, payload] : cases) {
    SCOPED_TRACE(operation + " " + payload);
    endpoints_.emplace();  // Attachment numbers start over.
    CefRefPtr<Handler> handler = new Handler;
    auto devtools = Get();
    ASSERT_TRUE(devtools->Start(handler));
    auto sink = Sink();
    sink->Event({}, operation, payload);
    EXPECT_EQ((Seen{"unavailable", "closed"}), handler->WaitFor(2));
    sink->Wait();
    EXPECT_FALSE(Send(devtools, "{}"));
    EXPECT_EQ(kDetachOperation, Operations().back());
  }
}

TEST_F(GuestDevToolsClient, GuestRefusalOrLossEndsTheChannel) {
  for (const bool refused : {true, false}) {
    CefRefPtr<Handler> handler = new Handler;
    auto devtools = Get();
    ASSERT_TRUE(devtools->Start(handler));
    auto sink = Sink();
    if (refused) {
      auto complete = std::move(calls_.back().complete);
      complete(ProviderResult::kUnavailable, 0, {});
    } else {
      sink->Event({}, kDetachedEvent, PackAttachment(2));
    }
    EXPECT_EQ((Seen{"unavailable", "closed"}), handler->WaitFor(2));
    sink->Wait();
  }
}

TEST_F(GuestDevToolsClient, ViewCloseWithAPendingReplyClosesOnce) {
  CefRefPtr<Handler> handler = new Handler;
  auto devtools = Get();
  ASSERT_TRUE(devtools->Start(handler));
  ASSERT_TRUE(Send(devtools, R"({"id":1,"method":"Runtime.enable"})"));
  auto sink = Sink();
  std::vector<Call> pending;
  {
    std::lock_guard lock(mutex_);
    view_closed_ = true;
    pending.swap(calls_);
  }
  sink->ViewEnded(ViewEnd::kClosed);
  for (auto& call : pending) {
    call.complete(ProviderResult::kCancelled, 0, {});
  }
  sink->ViewEnded(ViewEnd::kDisconnected);
  devtools->Stop();
  sink->Wait();
  EXPECT_EQ((Seen{"closed"}), handler->seen());
  EXPECT_FALSE(Get());
}

TEST_F(GuestDevToolsClient, LostConnectionIsUnavailableThenClosed) {
  CefRefPtr<Handler> handler = new Handler;
  auto devtools = Get();
  ASSERT_TRUE(devtools->Start(handler));
  auto sink = Sink();
  sink->ViewEnded(ViewEnd::kDisconnected);
  sink->ViewEnded(ViewEnd::kClosed);
  sink->Wait();
  EXPECT_EQ((Seen{"unavailable", "closed"}), handler->seen());
}

TEST_F(GuestDevToolsClient, StartOnAClosedViewHasNoCallback) {
  auto devtools = Get();
  view_closed_ = true;
  CefRefPtr<Handler> handler = new Handler;
  EXPECT_FALSE(devtools->Start(nullptr));
  EXPECT_FALSE(devtools->Start(handler));
  EXPECT_FALSE(Send(devtools, "{}"));
  EXPECT_TRUE(handler->seen().empty());
  EXPECT_TRUE(handler->HasOneRef());
}

TEST_F(GuestDevToolsClient, AClosedViewReturnsNoUnstartedEndpoint) {
  ASSERT_TRUE(Get());
  view_closed_ = true;
  EXPECT_FALSE(Get());
}

}  // namespace
}  // namespace alloy::guest::devtools
