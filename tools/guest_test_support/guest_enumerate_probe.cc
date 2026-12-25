// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// M8 Gap 2 (Clarification 9) enumeration and devicechange runtime proof in a
// guest view. Binds EnumerateCapture with AlloyCaptureBindGuestView ("bind
// <mode>") and executes "action <name>" commands, navigating to
// enumerate_probe.html.
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "enumerate_fixture.h"
#include "include/alloy/alloy_guest_session.h"
#include "include/cef_app.h"
#include "include/cef_parser.h"

namespace {

CefRefPtr<alloy_fixture::EnumerateCapture> SelectBoundFixture(
    CefRefPtr<alloy_fixture::EnumerateCapture> current,
    CefRefPtr<alloy_fixture::EnumerateCapture> candidate,
    bool bound) {
  return bound ? std::move(candidate) : std::move(current);
}

bool RunSelfTests() {
  CefRefPtr<alloy_fixture::EnumerateCapture> current =
      new alloy_fixture::EnumerateCapture("granted");
  CefRefPtr<alloy_fixture::EnumerateCapture> candidate =
      new alloy_fixture::EnumerateCapture("granted");
  if (SelectBoundFixture(current, candidate, false) != current) {
    std::cerr << "FAIL: failed bind must preserve current fixture\n";
    return false;
  }
  if (SelectBoundFixture(current, candidate, true) != candidate) {
    std::cerr << "FAIL: successful bind must adopt candidate fixture\n";
    return false;
  }
  if (SelectBoundFixture(nullptr, candidate, false) != nullptr) {
    std::cerr << "FAIL: failed initial bind must leave fixture null\n";
    return false;
  }
  return true;
}

void Print(const char* event, uint64_t document = 0, const CefString& value = {}) {
  auto result = CefDictionaryValue::Create();
  result->SetString("event", event);
  result->SetString("document", std::to_string(document));
  result->SetString("value", value);
  auto json = CefValue::Create();
  json->SetDictionary(result);
  alloy_fixture::WriteLine("ENUM_EVENT " +
                           CefWriteJSON(json, JSON_WRITER_DEFAULT).ToString());
}

class Probe final : public AlloyGuestSessionHandler,
                    public AlloyGuestViewHandler {
 public:
  bool Start() {
    auto settings = AlloyCreateGuestSettings("memory", "keep", "unavailable", true, "");
    session_ = AlloyStartGuestSession(settings, this);
    return !!session_;
  }

  void OnPrepared(CefRefPtr<AlloyGuestSession> session,
                  CefRefPtr<AlloyGuestProtection> protection,
                  CefRefPtr<AlloyGuestCapabilities>) override {
    Print("filesystem", 0, protection->GetFilesystem());
    Print("sandbox", 0, protection->GetSandbox());
    Print("scratch", 0, protection->GetScratchBacking());
    if (protection->GetFilesystem() != "unavailable" || !session->Accept()) {
      Print("error", 0, "PREPARED admission");
      session->Close();
    }
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session,
                      const CefString& state) override {
    Print("state", 0, state);
    if (state == "ACTIVE" && !session->CreateView(640, 480, this)) {
      Print("error", 0, "CreateView");
    }
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    Print("closed", 0, reason);
    closed_ = true;
  }
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    {
      std::lock_guard lock(mutex_);
      view_ = std::move(view);
    }
    Print("ready");
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t document,
                      const CefString& title) override {
    Print("title", document, title);
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t,
                            uint64_t document, int status) override {
    Print("load", document, std::to_string(status));
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString& reason) override {
    Print("view-closed", 0, reason);
  }

  void Command(const std::string& line) {
    std::istringstream input(line);
    std::string op;
    input >> op;
    CefRefPtr<AlloyGuestView> view;
    CefRefPtr<alloy_fixture::EnumerateCapture> fixture;
    {
      std::lock_guard lock(mutex_);
      view = view_;
      fixture = fixture_;
    }
    if (op == "close") {
      if (fixture) {
        fixture->Unbind();
      }
      session_->Close();
    } else if (!view) {
      Print("error", 0, "view unavailable");
    } else if (op == "navigate") {
      std::string url;
      input >> url;
      if (!view->Navigate(url)) Print("error", 0, "Navigate");
    } else if (op == "bind") {
      std::string mode;
      input >> mode;
      auto next = CefRefPtr<alloy_fixture::EnumerateCapture>(
          new alloy_fixture::EnumerateCapture(mode));
      const bool ok = next->Attach(AlloyCaptureBindGuestView(view, next));
      {
        std::lock_guard lock(mutex_);
        fixture_ = SelectBoundFixture(std::move(fixture_), std::move(next), ok);
      }
      Print("bound", 0, ok ? "ok" : "failed");
    } else if (op == "action") {
      std::string name;
      input >> name;
      const bool ok = fixture && fixture->RunAction(name);
      Print("ack", 0, name + (ok ? ":ok" : ":fail"));
    }
  }

  bool closed() const { return closed_; }

 private:
  std::mutex mutex_;
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<alloy_fixture::EnumerateCapture> fixture_;
  std::atomic<bool> closed_{false};
  IMPLEMENT_REFCOUNTING(Probe);
};

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--self-test") {
    return RunSelfTests() ? 0 : 1;
  }
  CefMainArgs args(argc, argv);
  if (int result = CefExecuteProcess(args, nullptr, nullptr); result >= 0) return result;
  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  if (!CefInitialize(args, settings, nullptr, nullptr)) return 1;
  CefRefPtr<Probe> probe = new Probe;
  if (!probe->Start()) return 2;
  std::string input;
  bool eof = false;
  while (!probe->closed()) {
    CefDoMessageLoopWork();
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    if (!eof && poll(&fd, 1, 2) > 0) {
      char buffer[4096];
      ssize_t size = read(STDIN_FILENO, buffer, sizeof(buffer));
      if (size <= 0) {
        eof = true;
        probe->Command("close");
      } else {
        input.append(buffer, size);
        for (auto newline = input.find('\n'); newline != std::string::npos;
             newline = input.find('\n')) {
          probe->Command(input.substr(0, newline));
          input.erase(0, newline + 1);
        }
      }
    } else if (eof) {
      poll(nullptr, 0, 2);
    }
  }
  CefDoMessageLoopWork();
  probe = nullptr;
  CefShutdown();
  return 0;
}
