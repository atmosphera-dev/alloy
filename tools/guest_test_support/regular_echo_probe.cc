// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// The phase 2C echo proof in a regular view: binds EchoCapture with
// AlloyCaptureBindBrowser and loads echo_probe.html. Usage:
//   alloy_regular_echo_probe <url> <delay_ms>,<reference>,<event> <scratch>
#include <iostream>
#include <sstream>
#include <string>

#include <functional>

#include "echo_fixture.h"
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

alloy_fixture::EchoOptions ParseSpec(const std::string& spec) {
  std::istringstream input(spec);
  std::string delay, reference, event;
  std::getline(input, delay, ',');
  std::getline(input, reference, ',');
  std::getline(input, event, ',');
  return {.delay_ms = std::stoi(delay), .reference = reference, .event = event};
}

class Client final : public CefClient,
                     public CefLifeSpanHandler,
                     public CefDisplayHandler,
                     public CefRenderHandler,
                     public CefPermissionHandler {
 public:
  Client(std::string url, alloy_fixture::EchoOptions options)
      : url_(std::move(url)), options_(std::move(options)) {}

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override { return this; }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    browser_ = browser;
    auto options = options_;
    // The view-close case: the app closes the browser mid-capture.
    options.close_view = [browser] {
      CefPostTask(TID_UI, new Task([browser] {
                    browser->GetHost()->CloseBrowser(true);
                  }));
    };
    fixture_ = new alloy_fixture::EchoCapture(std::move(options));
    if (!fixture_->Attach(AlloyCaptureBindBrowser(browser, fixture_))) {
      std::cerr << "Echo binding failed\n";
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    browser->GetMainFrame()->LoadURL(url_);
  }

  bool OnRequestMediaAccessPermission(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, const CefString&, uint32_t,
      CefRefPtr<CefMediaAccessCallback>) override {
    std::cerr << "Unexpected CEF media permission handler invocation\n";
    cef_called_ = true;
    return false;
  }

  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t,
                        const CefString& message, const CefString&, int) override {
    const auto text = message.ToString();
    std::cerr << "console: " << text << '\n';
    if (!text.starts_with("ALLOY_ECHO_RESULT ")) {
      return false;
    }
    alloy_fixture::WriteLine(text);
    result_ = !cef_called_;
    // The fixture's write counts come once its timeline is written.
    CloseWhenReported();
    return true;
  }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 320, 240);
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&,
               const void*, int, int) override {}
  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    browser_ = nullptr;
    CefQuitMessageLoop();
  }
  bool passed() const {
    return !cef_called_ && (result_ || options_.event == "close");
  }

 private:
  void CloseWhenReported() {
    if (!browser_) {
      return;
    }
    if (fixture_->reported()) {
      browser_->GetHost()->CloseBrowser(true);
      return;
    }
    CefRefPtr<Client> self(this);
    CefPostDelayedTask(TID_UI, new Task([self] { self->CloseWhenReported(); }),
                       50);
  }

  const std::string url_;
  const alloy_fixture::EchoOptions options_;
  CefRefPtr<CefBrowser> browser_;
  CefRefPtr<alloy_fixture::EchoCapture> fixture_;
  bool cef_called_ = false;
  bool result_ = false;
  IMPLEMENT_REFCOUNTING(Client);
};

}  // namespace

int main(int argc, char** argv) {
  // Chromium may overwrite argv while setting the process title.
  const std::string url = argc > 3 ? argv[1] : "";
  const std::string spec = argc > 3 ? argv[2] : "";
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
  CefRefPtr<Client> client = new Client(url, ParseSpec(spec));
  CefWindowInfo info;
  info.SetAsWindowless(kNullWindowHandle);
  info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
  if (CefBrowserHost::CreateBrowser(info, client, "about:blank",
                                    CefBrowserSettings{}, nullptr, nullptr)) {
    CefRunMessageLoop();
  }
  CefShutdown();
  return client->passed() ? 0 : 1;
}
