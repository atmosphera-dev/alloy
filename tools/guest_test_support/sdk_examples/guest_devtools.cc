// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// Standalone SDK consumer: open a protected guest, attach the private DevTools
// channel, then evaluate JavaScript and receive a console message and a network
// event. Open a second page, go back, and check that the first one returned.
// Compile strictly against an unpacked alloy-*-linux-x64 SDK archive.
// Pass a URL to inspect it instead of the built-in page.
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

#include "include/alloy/alloy_guest_session.h"
#include "include/cef_api_hash.h"
#include "include/cef_parser.h"

namespace {

constexpr char kPage[] =
    "data:text/html,<!doctype html><title>Guest DevTools</title>";
constexpr char kSecondPage[] =
    "data:text/html,<!doctype html><title>Second page</title>";
constexpr int kEvaluateId = 3;
constexpr int kFirstAddressId = 4;
constexpr int kReturnedAddressId = 5;

class Example final : public AlloyGuestSessionHandler,
                      public AlloyGuestViewHandler,
                      public AlloyGuestDevToolsHandler {
 public:
  explicit Example(std::string url) : url_(std::move(url)) {}

  bool Run() {
    auto settings = AlloyCreateGuestSettings("memory", "keep",
                                             "data-writes-denied", false, "");
    auto session = settings ? AlloyStartGuestSession(settings, this) : nullptr;
    if (!session) {
      return false;
    }
    std::unique_lock lock(mutex_);
    // Every path below ends the session, and its OnClosed comes last. A given
    // URL might never log or load, so stop waiting for its events eventually.
    const bool in_time = changed_.wait_for(lock, std::chrono::minutes(2),
                                           [this] { return closed_; });
    if (!in_time) {
      lock.unlock();
      Finish();
      lock.lock();
      changed_.wait(lock, [this] { return closed_; });
    }
    return in_time && evaluated_ && console_ && network_ && returned_ &&
           channel_closed_;
  }

  // AlloyGuestSessionHandler:
  void OnPrepared(CefRefPtr<AlloyGuestSession> session,
                  CefRefPtr<AlloyGuestProtection>,
                  CefRefPtr<AlloyGuestCapabilities> capabilities) override {
    {
      std::lock_guard lock(mutex_);
      session_ = session;
    }
    if (!capabilities->IsAvailable("devtools") || !session->Accept()) {
      session->Close();
    }
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session,
                      const CefString& state) override {
    if (state == "ACTIVE" && !session->CreateView(640, 480, this)) {
      session->Close();
    }
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    std::printf("Session closed: %s\n", reason.ToString().c_str());
    std::lock_guard lock(mutex_);
    session_ = nullptr;
    view_ = nullptr;
    devtools_ = nullptr;
    closed_ = true;
    changed_.notify_all();
  }

  // AlloyGuestViewHandler:
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    auto devtools = view->GetDevTools();
    {
      std::lock_guard lock(mutex_);
      view_ = view;
      devtools_ = devtools;
    }
    // Attached before the first page, so its own request is reported too.
    if (!devtools || !devtools->Start(this) ||
        !Send(R"({"id":1,"method":"Runtime.enable"})") ||
        !Send(R"({"id":2,"method":"Network.enable"})") ||
        !view->Navigate(url_)) {
      Finish();
    }
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t,
                      const CefString&) override {}
  // One request runs at a time, so each completion belongs to the current step.
  void OnNavigationComplete(CefRefPtr<AlloyGuestView> view, uint64_t request,
                            uint64_t, int status) override {
    if (!request) {
      return;  // The page's own navigation.
    }
    Step step;
    {
      std::lock_guard lock(mutex_);
      step = step_;
      if (step == Step::kSecondPage) {
        step_ = Step::kBack;
      }
    }
    bool ok = status >= 0;
    if (ok && step == Step::kFirstPage) {
      ok = Send(R"({"id":3,"method":"Runtime.evaluate","params":{"expression":)"
                R"("console.log('hello from the guest'); 6 * 7"}})") &&
           Send(R"({"id":4,"method":"Runtime.evaluate",)"
                R"("params":{"expression":"location.href"}})");
    } else if (ok && step == Step::kSecondPage) {
      ok = view->GoBack() != 0;
    } else if (ok) {
      ok = Send(R"({"id":5,"method":"Runtime.evaluate",)"
                R"("params":{"expression":"location.href"}})");
    }
    if (!ok) {
      Finish();
    }
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString&) override {}

  // AlloyGuestDevToolsHandler:
  void OnMessage(const void* message, size_t message_size) override {
    auto parsed = CefParseJSON(message, message_size, JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) {
      return;
    }
    auto value = parsed->GetDictionary();
    const auto method = value->GetString("method").ToString();
    const int id = value->GetInt("id");
    auto reply = value->GetDictionary("result");
    auto answer = reply ? reply->GetDictionary("result") : nullptr;
    CefRefPtr<AlloyGuestView> leave;
    bool done = false;
    {
      std::lock_guard lock(mutex_);
      if (id == kEvaluateId && answer) {
        std::printf("Evaluated: %d\n", answer->GetInt("value"));
        evaluated_ = answer->GetInt("value") == 42;
      } else if (id == kFirstAddressId && answer) {
        first_address_ = answer->GetString("value").ToString();
        step_ = Step::kSecondPage;
        leave = view_;
      } else if (id == kReturnedAddressId && answer) {
        returned_ = !first_address_.empty() &&
                    answer->GetString("value").ToString() == first_address_;
        std::puts(returned_ ? "Back on the first page" : "Back went elsewhere");
      } else if (method == "Runtime.consoleAPICalled" && !console_) {
        std::puts("Console message received");
        console_ = true;
      } else if (method == "Network.requestWillBeSent" && !network_) {
        std::puts("Network event received");
        network_ = true;
      }
      done = evaluated_ && console_ && network_ && returned_;
    }
    if (done || (leave && !leave->Navigate(kSecondPage))) {
      Finish();
    }
  }
  void OnUnavailable() override { std::fputs("DevTools unavailable\n", stderr); }
  void OnClosed() override {
    {
      std::lock_guard lock(mutex_);
      channel_closed_ = true;
    }
    Finish();  // Also ends the session after a failed channel.
  }

 private:
  enum class Step { kFirstPage, kSecondPage, kBack };

  bool Send(const std::string& command) {
    CefRefPtr<AlloyGuestDevTools> devtools;
    {
      std::lock_guard lock(mutex_);
      devtools = devtools_;
    }
    return devtools && devtools->SendMessage(command.data(), command.size());
  }
  // Detach first, then close: each endpoint's OnClosed precedes the session's.
  void Finish() {
    CefRefPtr<AlloyGuestDevTools> devtools;
    CefRefPtr<AlloyGuestSession> session;
    {
      std::lock_guard lock(mutex_);
      devtools = devtools_;
      session = session_;
    }
    if (devtools) {
      devtools->Stop();
    }
    if (session) {
      session->Close();
    }
  }

  const std::string url_;
  std::mutex mutex_;
  std::condition_variable changed_;
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<AlloyGuestDevTools> devtools_;
  Step step_ = Step::kFirstPage;
  std::string first_address_;
  bool evaluated_ = false;
  bool console_ = false;
  bool network_ = false;
  bool returned_ = false;
  bool channel_closed_ = false;
  bool closed_ = false;
  IMPLEMENT_REFCOUNTING(Example);
};

}  // namespace

int main(int argc, char** argv) {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::strcmp(hash, CEF_API_HASH_PLATFORM) != 0) {
    std::fputs("SDK API hash mismatch\n", stderr);
    return 1;
  }
  CefRefPtr<Example> example = new Example(argc > 1 ? argv[1] : kPage);
  if (!example->Run()) {
    std::fputs("Guest DevTools example failed\n", stderr);
    return 1;
  }
  std::printf("GUEST_DEVTOOLS_EXAMPLE_PASS %s\n", hash);
  return 0;
}
