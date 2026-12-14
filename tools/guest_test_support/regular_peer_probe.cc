// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// The phase 2C WebRTC loopback peer proof in a regular view: binds PeerCapture
// with AlloyCaptureBindBrowser and loads peer_probe.html. Usage:
//   alloy_regular_peer_probe <url> <mode> <scratch>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>

#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_parser.h"
#include "include/cef_task.h"
#include "peer_fixture.h"

namespace {

bool IsPassingPeerResult(const std::string& text) {
  constexpr std::string_view kPrefix = "ALLOY_PEER_RESULT ";
  if (!text.starts_with(kPrefix)) {
    return false;
  }
  const auto json = CefParseJSON(std::string(text.substr(kPrefix.size())),
                                 JSON_PARSER_RFC);
  if (!json || json->GetType() != VTYPE_DICTIONARY) {
    return false;
  }
  auto dict = json->GetDictionary();
  return dict && !dict->HasKey("error");
}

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
    fixture_ = new alloy_fixture::PeerCapture(mode_);
    if (!fixture_->Attach(AlloyCaptureBindBrowser(browser, fixture_))) {
      std::cerr << "Peer binding failed\n";
      browser->GetHost()->CloseBrowser(true);
      return;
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
    if (text == "ALLOY_PEER_READY") {
      alloy_fixture::WriteLine(text);
      CefMouseEvent click;
      click.x = 24;
      click.y = 24;
      browser->GetHost()->SendMouseClickEvent(click, MBT_LEFT, false, 1);
      browser->GetHost()->SendMouseClickEvent(click, MBT_LEFT, true, 1);
      return true;
    }
    if (text == "ALLOY_PEER_REVOKE") {
      alloy_fixture::WriteLine(text);
      if (fixture_) {
        fixture_->RevokeActiveDocument();
      }
      return true;
    }
    if (!text.starts_with("ALLOY_PEER_RESULT ")) {
      return false;
    }
    alloy_fixture::WriteLine(text);
    result_ = !cef_called_ && IsPassingPeerResult(text);
    AwaitSettled(browser, 100);
    return true;
  }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 640, 480);
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&,
               const void*, int, int) override {}
  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    browser_ = nullptr;
    CefQuitMessageLoop();
  }
  bool passed() const {
    return !cef_called_ && result_ && (!fixture_ || !fixture_->faulted());
  }

 private:
  void AwaitSettled(CefRefPtr<CefBrowser> browser, int attempts) {
    if (!fixture_ || attempts == 0 || fixture_->settled()) {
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
  CefRefPtr<CefBrowser> browser_;
  CefRefPtr<alloy_fixture::PeerCapture> fixture_;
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
