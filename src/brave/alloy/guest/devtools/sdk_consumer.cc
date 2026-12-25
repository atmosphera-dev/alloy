// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Synthetic app-side public SDK consumer for tools/guest_devtools_probe.py.
// One JSON command per input line, one GUEST_EVENT line per callback. Output
// is test observation of synthetic pages, not a product log.
#include "include/alloy/alloy_guard.h"
#include "include/alloy/alloy_guest_session.h"
#include "include/alloy/alloy_status.h"
#include "include/cef_api_hash.h"
#include "include/cef_parser.h"

#include <condition_variable>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {
std::mutex output_mutex;

void Event(const char* kind, CefRefPtr<CefDictionaryValue> details = nullptr) {
  if (!details) details = CefDictionaryValue::Create();
  details->SetString("name", "guest");
  details->SetString("event", kind);
  auto value = CefValue::Create();
  value->SetDictionary(details);
  const auto line = CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString();
  std::lock_guard guard(output_mutex);
  std::cout << "GUEST_EVENT " << line << std::endl;
}

CefRefPtr<CefDictionaryValue> Number(const char* key, int value) {
  auto data = CefDictionaryValue::Create();
  data->SetInt(key, value);
  return data;
}

class App;

// One channel's observations, numbered in start order.
class Channel final : public AlloyGuestDevToolsHandler {
 public:
  Channel(int id, CefRefPtr<App> app, int view, bool restart)
      : id_(id), app_(std::move(app)), view_(view), restart_(restart) {}
  void OnMessage(const void* message, size_t size) override {
    auto data = Number("channel", id_);
    data->SetString("message", std::string(static_cast<const char*>(message), size));
    Event("cdp", data);
  }
  void OnUnavailable() override { Event("cdp-unavailable", Number("channel", id_)); }
  void OnClosed() override;

 private:
  const int id_;
  CefRefPtr<App> app_;
  const int view_;
  const bool restart_;
  IMPLEMENT_REFCOUNTING(Channel);
};

class App final : public AlloyGuestSessionHandler,
                  public AlloyGuestViewHandler,
                  public AlloyGuardUpdateCallback {
 public:
  bool StartSession(const CefString& required) {
    auto settings = AlloyCreateGuestSettings("memory", "keep", required,
                                             required == "unavailable", "");
    auto session = settings ? AlloyStartGuestSession(settings, this) : nullptr;
    std::lock_guard guard(mutex_);
    if (session && !closed_) session_ = session;
    return !!session;
  }
  void OnPrepared(CefRefPtr<AlloyGuestSession> session,
                  CefRefPtr<AlloyGuestProtection> protection,
                  CefRefPtr<AlloyGuestCapabilities> capabilities) override {
    auto data = CefDictionaryValue::Create();
    data->SetString("filesystem", protection->GetFilesystem());
    data->SetString("scratch", protection->GetScratchBacking());
    data->SetString("sandbox", protection->GetSandbox());
    data->SetString("limits", protection->GetLimits());
    data->SetBool("devtools", capabilities->IsAvailable("devtools"));
    auto status = AlloyQueryCapability(ALLOY_CAPABILITY_GUEST_DEVTOOLS);
    data->SetBool("capability", status &&
                  status->GetState() == ALLOY_CAPABILITY_AVAILABLE);
    Event("prepared", data);
    session->Accept();
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession>, const CefString& state) override {
    auto data = CefDictionaryValue::Create();
    data->SetString("state", state);
    Event("state", data);
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    auto data = CefDictionaryValue::Create();
    data->SetString("reason", reason);
    Event("closed", data);
    std::lock_guard guard(mutex_);
    closed_ = true;
    session_ = nullptr;
    views_.clear();
    channels_.clear();
    cv_.notify_all();
  }
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    const int id = static_cast<int>(view->GetId());
    { std::lock_guard guard(mutex_); views_[id] = view; }
    Event("view-ready", Number("view", id));
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView> view, uint64_t,
                      const CefString& title) override {
    auto data = Number("view", static_cast<int>(view->GetId()));
    data->SetString("title", title);
    Event("title", data);
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView> view, uint64_t request,
                            uint64_t document, int status) override {
    auto data = Number("view", static_cast<int>(view->GetId()));
    data->SetInt("request", static_cast<int>(request));
    data->SetInt("document", static_cast<int>(document));
    data->SetInt("status", status);
    Event("load", data);
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView> view, const CefString& reason) override {
    auto data = Number("view", static_cast<int>(view->GetId()));
    data->SetString("reason", reason);
    Event("view-closed", data);
  }
  void OnComplete(bool success) override {
    auto data = CefDictionaryValue::Create();
    data->SetBool("ok", success);
    Event("policy", data);
  }
  void StartChannel(int view_id, bool restart) {
    auto view = View(view_id);
    auto devtools = view ? view->GetDevTools() : nullptr;
    int id;
    {
      std::lock_guard guard(mutex_);
      id = next_channel_++;
      if (devtools) channels_[id] = devtools;
    }
    auto data = Number("channel", id);
    data->SetBool("ok", devtools &&
                  devtools->Start(new Channel(id, this, view_id, restart)));
    Event("cdp-started", data);
  }
  // False ends the program.
  bool Command(const std::string& line) {
    CefRefPtr<AlloyGuestSession> session;
    { std::lock_guard guard(mutex_); session = session_; }
    if (line == "quit") {
      if (session) session->Close();
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [this] { return closed_ || !started_; });
      return false;
    }
    auto parsed = CefParseJSON(line, JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) {
      Event("invalid-command");
      return true;
    }
    auto command = parsed->GetDictionary();
    const auto operation = command->GetString("op").ToString();
    bool ok = false;
    if (operation == "start") {
      { std::lock_guard guard(mutex_); started_ = true; }
      ok = StartSession(command->GetString("required"));
      if (!ok) { std::lock_guard guard(mutex_); started_ = false; }
    } else if (operation == "create") {
      ok = session && session->CreateView(640, 480, this);
    } else if (operation == "navigate") {
      auto view = View(command->GetInt("view"));
      ok = view && view->Navigate(command->GetString("url"));
    } else if (operation == "back") {
      auto view = View(command->GetInt("view"));
      ok = view && view->GoBack();
    } else if (operation == "deny-host") {
      std::vector<CefString> hosts{command->GetString("host")};
      auto policy = AlloyCreateParentalPolicy(0, hosts);
      ok = session && policy && session->SetParentalPolicy(policy, this);
    } else if (operation == "cdp-start") {
      StartChannel(command->GetInt("view"), command->GetBool("restart"));
      ok = true;
    } else if (operation == "cdp-send") {
      auto devtools = Endpoint(command->GetInt("channel"));
      const auto message = command->GetString("message").ToString();
      ok = devtools && devtools->SendMessage(message.data(), message.size());
    } else if (operation == "cdp-stop") {
      auto devtools = Endpoint(command->GetInt("channel"));
      if (devtools) devtools->Stop();
      ok = !!devtools;
    } else if (operation == "close-view") {
      auto view = View(command->GetInt("view"));
      if (view) view->Close();
      ok = !!view;
    } else if (operation == "close") {
      if (session) session->Close();
      ok = !!session;
    }
    auto data = CefDictionaryValue::Create();
    data->SetString("op", operation);
    data->SetBool("ok", ok);
    Event("queued", data);
    return true;
  }

 private:
  CefRefPtr<AlloyGuestView> View(int id) {
    std::lock_guard guard(mutex_);
    auto found = views_.find(id);
    return found == views_.end() ? nullptr : found->second;
  }
  CefRefPtr<AlloyGuestDevTools> Endpoint(int id) {
    std::lock_guard guard(mutex_);
    auto found = channels_.find(id);
    return found == channels_.end() ? nullptr : found->second;
  }
  std::mutex mutex_;
  std::condition_variable cv_;
  bool started_ = false;
  bool closed_ = false;
  int next_channel_ = 1;
  CefRefPtr<AlloyGuestSession> session_;
  std::map<int, CefRefPtr<AlloyGuestView>> views_;
  std::map<int, CefRefPtr<AlloyGuestDevTools>> channels_;
  IMPLEMENT_REFCOUNTING(App);
};

void Channel::OnClosed() {
  Event("cdp-closed", Number("channel", id_));
  // Starting again from inside the final callback is part of the contract.
  if (restart_) app_->StartChannel(view_, false);
  app_ = nullptr;
}
}  // namespace

int main() {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::string(hash) != CEF_API_HASH_PLATFORM) return 2;
  CefRefPtr<App> app = new App;
  std::string line;
  while (std::getline(std::cin, line)) {
    if (!app->Command(line)) {
      Event("finished");
      return 0;
    }
  }
  app->Command("quit");
  return 1;
}
