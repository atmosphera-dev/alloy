// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <dlfcn.h>

#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_load_handler.h"
#include "include/cef_task.h"

namespace {

using Bind = bool (*)(int, const char*);
using Control = bool (*)(int, const char*);

// One regular view with the Verify-only numbered display provider. The page
// drives the fixture through console commands; the runner checks the
// provider's printed receipts.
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
    if (mode_ != "unbound") {
      auto bind = reinterpret_cast<Bind>(
          dlsym(RTLD_DEFAULT, "alloy_test_bind_numbered_display"));
      control_ = reinterpret_cast<Control>(
          dlsym(RTLD_DEFAULT, "alloy_test_control_numbered_display"));
      if (!bind || !control_ || !bind(browser->GetIdentifier(), mode_.c_str())) {
        std::cerr << "Verify display binding failed\n";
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

  bool OnShowPermissionPrompt(CefRefPtr<CefBrowser>, uint64_t,
                              const CefString&, uint32_t,
                              CefRefPtr<CefPermissionPromptCallback>) override {
    std::cerr << "Unexpected CEF permission prompt\n";
    cef_called_ = true;
    return false;
  }

  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t,
                        const CefString& message, const CefString&, int) override {
    const std::string text = message.ToString();
    std::string_view command(text);
    if (!command.starts_with("ALLOY_DISPLAY_"))
      return false;
    command.remove_prefix(sizeof("ALLOY_DISPLAY_") - 1);
    std::cout << text << std::endl;
    if (command == "READY") {
      // A trusted click through the same input path a user would take.
      CefMouseEvent click;
      click.x = 24;
      click.y = 24;
      browser->GetHost()->SendMouseClickEvent(click, MBT_LEFT, false, 1);
      browser->GetHost()->SendMouseClickEvent(click, MBT_LEFT, true, 1);
    } else if (command == "NAVIGATE") {
      browser->GetMainFrame()->LoadURL(url_.substr(0, url_.find('?')) +
                                       "?mode=after-navigation");
    } else if (command == "CLOSE") {
      // The embedder closes the view during capture; the runner checks the
      // provider's view-closed receipts.
      passed_ = !cef_called_;
      browser->GetHost()->CloseBrowser(true);
    } else if (command.starts_with("RESULT ")) {
      passed_ = !cef_called_ && command.starts_with("RESULT PASS ") &&
                (!control_ || mode_ == "navigate" ||
                 control_(browser->GetIdentifier(), "VERIFY"));
      // A stopped audio track ends once its input pipe closes; close the
      // view only after the provider has every ending.
      AwaitSettled(browser, 100);
    } else if (!control_ ||
               !control_(browser->GetIdentifier(), std::string(command).c_str())) {
      std::cerr << "Display control failed: " << command << '\n';
      browser->GetHost()->CloseBrowser(true);
    } else if (command == "SUBMIT_MUTED") {
      browser->GetMainFrame()->ExecuteJavaScript(
          "window.displayMutedFrameSubmitted()", url_, 0);
    } else if (command == "AWAIT_REFRESH") {
      browser->GetMainFrame()->ExecuteJavaScript(
          "window.displayRefreshArmed()", url_, 0);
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

  void AwaitSettled(CefRefPtr<CefBrowser> browser, int attempts) {
    if (!control_ || attempts == 0 ||
        control_(browser->GetIdentifier(), "SETTLED")) {
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    CefPostDelayedTask(TID_UI, new AwaitTask(this, browser, attempts - 1), 50);
  }

 private:
  class AwaitTask final : public CefTask {
   public:
    AwaitTask(CefRefPtr<Client> client, CefRefPtr<CefBrowser> browser,
              int attempts)
        : client_(client), browser_(browser), attempts_(attempts) {}
    void Execute() override { client_->AwaitSettled(browser_, attempts_); }

   private:
    const CefRefPtr<Client> client_;
    const CefRefPtr<CefBrowser> browser_;
    const int attempts_;
    IMPLEMENT_REFCOUNTING(AwaitTask);
  };

  const std::string url_;
  const std::string mode_;
  Control control_ = nullptr;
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
  if (int result = CefExecuteProcess(args, nullptr, nullptr); result >= 0)
    return result;
  if (url.empty())
    return 2;
  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  CefString(&settings.root_cache_path) = scratch + "/cef-cache";
  if (!CefInitialize(args, settings, nullptr, nullptr))
    return 1;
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
