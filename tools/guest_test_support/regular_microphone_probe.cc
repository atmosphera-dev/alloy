// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <iostream>
#include <string>

#include "include/cef_app.h"
#include "capture_fixture.h"
#include "include/cef_client.h"

namespace {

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
    if (mode_ == "capture" || mode_ == "consent-denied" || mode_ == "mixed") {
      fixture_ = new alloy_fixture::NumberedCapture(
          {.microphone_allow = mode_ != "consent-denied",
           .microphone_receipts = true});
      if (!fixture_->Attach(AlloyCaptureBindBrowser(browser, fixture_))) {
        std::cerr << "Microphone binding failed\n";
        browser->GetHost()->CloseBrowser(true);
        return;
      }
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

  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t,
                        const CefString& message, const CefString&, int) override {
    auto text = message.ToString();
    std::cerr << "console: " << text << '\n';  // The page's own report.
    if (text == "ALLOY_MIC_READY") {
      CefMouseEvent click;
      click.x = 24;
      click.y = 24;
      browser->GetHost()->SendMouseClickEvent(click, MBT_LEFT, false, 1);
      browser->GetHost()->SendMouseClickEvent(click, MBT_LEFT, true, 1);
    } else if (text.starts_with("ALLOY_MIC_RESULT ")) {
      alloy_fixture::WriteLine(text);
      passed_ = !cef_called_ && text.starts_with("ALLOY_MIC_RESULT PASS ");
      browser->GetHost()->CloseBrowser(true);
    } else {
      return false;
    }
    return true;
  }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 800, 600);
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&,
               const void*, int, int) override {}
  void OnBeforeClose(CefRefPtr<CefBrowser>) override { CefQuitMessageLoop(); }
  bool passed() const { return passed_; }

 private:
  const std::string url_;
  const std::string mode_;
  CefRefPtr<alloy_fixture::NumberedCapture> fixture_;
  bool cef_called_ = false;
  bool passed_ = false;
  IMPLEMENT_REFCOUNTING(Client);
};

}  // namespace

int main(int argc, char** argv) {
  // Chromium may overwrite argv while setting the process title.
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
