// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// M8 Gap 2 (Clarification 9) enumeration and devicechange runtime proof in a
// regular view. Binds EnumerateCapture with AlloyCaptureBindBrowser (except in
// "unbound" mode) and executes stdin commands ("action <name>", "close") so
// the runner's HTTP /action endpoint synchronizes SetDevices/RevokeGrants with
// enumerate_probe.html.
// Usage: alloy_regular_enumerate_probe <url> <mode> <scratch>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "enumerate_fixture.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_task.h"

namespace {

class Task final : public CefTask {
 public:
  explicit Task(std::function<void()> run) : run_(std::move(run)) {}
  void Execute() override { run_(); }

 private:
  std::function<void()> run_;
  IMPLEMENT_REFCOUNTING(Task);
};

class Client final : public CefClient,
                     public CefLifeSpanHandler,
                     public CefDisplayHandler,
                     public CefRenderHandler,
                     public CefPermissionHandler {
 public:
  Client(std::string url, std::string mode)
      : url_(std::move(url)), mode_(std::move(mode)) {}

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override { return this; }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    browser_ = browser;
    if (mode_ != "unbound") {
      auto fixture = CefRefPtr<alloy_fixture::EnumerateCapture>(
          new alloy_fixture::EnumerateCapture(mode_));
      if (!fixture->Attach(AlloyCaptureBindBrowser(browser, fixture))) {
        std::cerr << "Enumerate binding failed\n";
        browser->GetHost()->CloseBrowser(true);
        return;
      }
      std::lock_guard lock(mutex_);
      fixture_ = std::move(fixture);
    }
    browser->GetHost()->SetFocus(true);
    browser->GetMainFrame()->LoadURL(url_);
  }

  bool OnRequestMediaAccessPermission(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, const CefString&, uint32_t,
      CefRefPtr<CefMediaAccessCallback>) override {
    std::cerr << "Unexpected CEF media permission handler invocation\n";
    cef_called_ = true;
    return false;
  }

  bool OnShowPermissionPrompt(CefRefPtr<CefBrowser>, uint64_t,
                              const CefString&, uint32_t,
                              CefRefPtr<CefPermissionPromptCallback>) override {
    std::cerr << "Unexpected CEF permission prompt\n";
    cef_called_ = true;
    return false;
  }

  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t,
                        const CefString& message, const CefString&, int) override {
    const auto text = message.ToString();
    std::cerr << "console: " << text << '\n';
    if (text.starts_with("ALLOY_ENUM_START ")) {
      alloy_fixture::WriteLine(text);
      return true;
    }
    if (!text.starts_with("ALLOY_ENUM_RESULT ")) {
      return false;
    }
    alloy_fixture::WriteLine(text);
    result_ = !cef_called_;
    CefRefPtr<alloy_fixture::EnumerateCapture> fixture;
    {
      std::lock_guard lock(mutex_);
      fixture = fixture_;
    }
    if (fixture) {
      fixture->Unbind();
    }
    AwaitSettled(browser, 100);
    return true;
  }

  void RunStdinCommand(const std::string& line) {
    std::istringstream input(line);
    std::string op;
    input >> op;
    if (op == "action") {
      std::string name;
      input >> name;
      CefRefPtr<alloy_fixture::EnumerateCapture> fixture;
      {
        std::lock_guard lock(mutex_);
        fixture = fixture_;
      }
      const bool ok = fixture && fixture->RunAction(name);
      alloy_fixture::WriteLine(std::string("ALLOY_ENUM_ACK ") + name + " " +
                               (ok ? "ok" : "fail"));
    }
  }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 640, 480);
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&,
               const void*, int, int) override {}
  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    closing_ = true;
    browser_ = nullptr;
    CefQuitMessageLoop();
  }
  bool passed() const {
    std::lock_guard lock(mutex_);
    return !cef_called_ && result_ && (!fixture_ || !fixture_->faulted());
  }
  bool closing() const { return closing_; }

 private:
  void AwaitSettled(CefRefPtr<CefBrowser> browser, int attempts) {
    CefRefPtr<alloy_fixture::EnumerateCapture> fixture;
    {
      std::lock_guard lock(mutex_);
      fixture = fixture_;
    }
    if (!fixture || attempts == 0 || fixture->settled()) {
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    CefRefPtr<Client> self(this);
    CefPostDelayedTask(
        TID_UI,
        new Task([self, browser, attempts] {
          self->AwaitSettled(browser, attempts - 1);
        }),
        50);
  }

  const std::string url_;
  const std::string mode_;
  mutable std::mutex mutex_;
  CefRefPtr<CefBrowser> browser_;
  CefRefPtr<alloy_fixture::EnumerateCapture> fixture_;
  std::atomic<bool> closing_{false};
  bool cef_called_ = false;
  bool result_ = false;
  IMPLEMENT_REFCOUNTING(Client);
};

}  // namespace

int main(int argc, char** argv) {
  const std::string url = argc > 3 ? argv[1] : "";
  const std::string mode = argc > 3 ? argv[2] : "";
  const std::string scratch = argc > 3 ? argv[3] : "";
  CefMainArgs args(argc, argv);
  if (int result = CefExecuteProcess(args, nullptr, nullptr); result >= 0) {
    return result;
  }
  if (url.empty()) {
    return 2;
  }
  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  CefString(&settings.root_cache_path) = scratch + "/cef-cache";
  if (!CefInitialize(args, settings, nullptr, nullptr)) {
    return 1;
  }
  CefRefPtr<Client> client = new Client(url, mode);
  std::thread reader([client] {
    std::string input;
    while (!client->closing()) {
      pollfd fd{STDIN_FILENO, POLLIN, 0};
      const int ready = poll(&fd, 1, 20);
      if (ready <= 0) {
        continue;
      }
      char buffer[1024];
      const ssize_t size = read(STDIN_FILENO, buffer, sizeof(buffer));
      if (size <= 0) {
        break;
      }
      input.append(buffer, size);
      for (auto nl = input.find('\n'); nl != std::string::npos;
           nl = input.find('\n')) {
        client->RunStdinCommand(input.substr(0, nl));
        input.erase(0, nl + 1);
      }
    }
  });
  CefWindowInfo info;
  info.SetAsWindowless(kNullWindowHandle);
  info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
  if (CefBrowserHost::CreateBrowser(info, client, "about:blank",
                                    CefBrowserSettings{}, nullptr, nullptr)) {
    CefRunMessageLoop();
  }
  reader.join();
  CefShutdown();
  return client->passed() ? 0 : 1;
}
