// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// An app of a guest that gives navigation commands quickly one after the other.
// Uses the translated SDK only.
//
// quick_navigation_probe <memory|stateless> <data directory>
// Commands, one a line: view <name> | run <microseconds in between>
// <view>=<command>... | look <view> | quit. In a run a command is go:<url>, back,
// forward, reload, stop, or page:<url>, frame:<url> or form:<url>, which lets the
// page itself, its frame or a form of it go there as after a click of a person. Each
// event is a line of JSON.
#include <chrono>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "include/alloy/alloy_guest_devtools.h"
#include "include/alloy/alloy_guest_session.h"
#include "include/cef_api_hash.h"
#include "include/cef_parser.h"

namespace {
using Fields = CefRefPtr<CefDictionaryValue>;

void Emit(const std::string& event, const std::string& view, Fields fields = nullptr) {
  if (!fields) fields = CefDictionaryValue::Create();
  fields->SetString("event", event);
  fields->SetString("view", view);
  auto value = CefValue::Create();
  value->SetDictionary(fields);
  std::printf("%s\n", CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString().c_str());
  std::fflush(stdout);
}

// The answer comes in line with the navigation states.
class Settled final : public AlloyEffectiveProtectionCallback {
 public:
  explicit Settled(std::string view) : view_(std::move(view)) {}
  void OnComplete(CefRefPtr<AlloyEffectiveProtection>) override { Emit("settled", view_); }

 private:
  const std::string view_;
  IMPLEMENT_REFCOUNTING(Settled);
};

class View final : public AlloyGuestViewHandler, public AlloyGuestDevToolsHandler {
 public:
  explicit View(std::string name) : name_(std::move(name)) {}
  uint64_t Do(const std::string& command) {
    auto view = Get();
    if (command == "back") return view->GoBack();
    if (command == "forward") return view->GoForward();
    if (command == "reload") return view->Reload(false);
    if (command.starts_with("go:")) return view->Navigate(command.substr(3));
    if (command == "stop") view->Stop();
    if (command.starts_with("form:"))
      Evaluate(2, "let form=document.createElement('form');form.method='post';form.action='" + command.substr(5) +
               "';document.body.append(form);form.submit()");
    if (command.starts_with("frame:"))
      Evaluate(2, "document.querySelector('iframe').contentWindow.location.href='" + command.substr(6) + "'");
    if (command.starts_with("page:")) Evaluate(2, "location.href='" + command.substr(5) + "'");
    return 0;
  }
  void Asked(const std::string& command, uint64_t request) {
    auto fields = CefDictionaryValue::Create();
    fields->SetString("command", command);
    fields->SetInt("request", static_cast<int>(request));
    Emit("asked", name_, fields);
  }
  void Look() {
    Evaluate(1, "location.href+' '+document.title");
    Get()->GetEffectiveProtection("http://settled.localhost", new Settled(name_));
  }

  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    auto devtools = view->GetDevTools();
    devtools->Start(this);
    { std::lock_guard lock(mutex_); view_ = view; devtools_ = devtools; }
    Emit("ready", name_);
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t document, const CefString& title) override {
    auto fields = CefDictionaryValue::Create();
    fields->SetDouble("document", static_cast<double>(document));
    fields->SetString("title", title);
    Emit("title", name_, fields);
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t request, uint64_t document,
                            int status) override {
    auto fields = CefDictionaryValue::Create();
    fields->SetInt("request", request < 1u << 31 ? static_cast<int>(request) : 0);
    fields->SetDouble("document", static_cast<double>(document));
    fields->SetInt("status", status);
    Emit("load", name_, fields);
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString& url, bool can_go_back,
                                bool can_go_forward, bool is_loading) override {
    auto fields = CefDictionaryValue::Create();
    fields->SetString("url", url);
    fields->SetBool("back", can_go_back);
    fields->SetBool("forward", can_go_forward);
    fields->SetBool("loading", is_loading);
    Emit("state", name_, fields);
  }
  void OnRendererGone(CefRefPtr<AlloyGuestView>, uint64_t) override { Emit("gone", name_); }
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString&) override {}

  void OnMessage(const void* message, size_t size) override {
    auto parsed = CefParseJSON(message, size, JSON_PARSER_RFC);
    auto reply = parsed && parsed->GetType() == VTYPE_DICTIONARY ? parsed->GetDictionary() : nullptr;
    if (!reply || reply->GetInt("id") != 1) return;
    auto result = reply->GetDictionary("result");
    auto value = result ? result->GetDictionary("result") : nullptr;
    auto fields = CefDictionaryValue::Create();
    fields->SetString("page", value ? value->GetString("value") : CefString());
    Emit("look", name_, fields);
  }
  void OnUnavailable() override {}
  void OnClosed() override {}

 private:
  CefRefPtr<AlloyGuestView> Get() {
    std::lock_guard lock(mutex_);
    return view_;
  }
  void Evaluate(int id, const std::string& script) {
    CefRefPtr<AlloyGuestDevTools> devtools;
    { std::lock_guard lock(mutex_); devtools = devtools_; }
    const auto message = "{\"id\":" + std::to_string(id) + ",\"method\":\"Runtime.evaluate\",\"params\":"
        "{\"userGesture\":true,\"expression\":\"" + script + "\"}}";
    devtools->SendMessage(message.data(), message.size());
  }
  const std::string name_;
  std::mutex mutex_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<AlloyGuestDevTools> devtools_;
  IMPLEMENT_REFCOUNTING(View);
};

class Applied final : public AlloyGuardUpdateCallback {
 public:
  void OnComplete(bool) override { Emit("active", ""); }

 private:
  IMPLEMENT_REFCOUNTING(Applied);
};

class Session final : public AlloyGuestSessionHandler {
 public:
  void OnPrepared(CefRefPtr<AlloyGuestSession> session, CefRefPtr<AlloyGuestProtection>,
                  CefRefPtr<AlloyGuestCapabilities>) override { session->Accept(); }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session, const CefString& state) override {
    if (state == "ACTIVE") session->SetAdblockMode(static_cast<alloy_adblock_mode_t>(0), new Applied);
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString&) override { Emit("closed", ""); }

 private:
  IMPLEMENT_REFCOUNTING(Session);
};
}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  cef_api_hash(CEF_API_VERSION, 0);
  auto settings = AlloyCreateGuestSettings(argv[1], "keep", "unavailable", true, argv[2]);
  CefRefPtr<AlloyGuestSession> session =
      settings ? AlloyStartGuestSession(settings, new Session) : nullptr;
  if (!session) return 3;
  std::map<std::string, CefRefPtr<View>> views;
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream words(line);
    std::string verb, word;
    words >> verb >> word;
    if (verb == "quit") break;
    if (verb == "view") {
      views[word] = new View(word);
      session->CreateView(640, 480, views[word]);
    } else if (verb == "look") {
      views[word]->Look();
    } else if (verb == "run") {
      const std::chrono::microseconds pause(std::stoi(word));
      struct Given { CefRefPtr<View> view; std::string command; uint64_t request; };
      std::vector<Given> commands;
      while (words >> word) {
        const auto split = word.find('=');
        commands.push_back({views[word.substr(0, split)], word.substr(split + 1), 0});
      }
      // Nothing is printed in between: that would be a pause of its own.
      for (auto& [view, command, request] : commands) {
        if (pause.count() && command.data() != commands.front().command.data())
          std::this_thread::sleep_for(pause);
        request = view->Do(command);
      }
      for (auto& [view, command, request] : commands) view->Asked(command, request);
    }
  }
  session->Close();
  std::getline(std::cin, line);  // Until the driver has seen the end.
  return 0;
}
