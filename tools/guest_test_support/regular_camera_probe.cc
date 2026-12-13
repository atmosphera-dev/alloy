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
#include "include/cef_request_handler.h"
#include "include/cef_task.h"

namespace {

using Bind = bool (*)(int, const char*);
using BindMic = bool (*)(int, bool);
using Control = bool (*)(int, const char*);
using Ended = int (*)(int);

class Client final : public CefClient,
                     public CefLifeSpanHandler,
                     public CefDisplayHandler,
                     public CefLoadHandler,
                     public CefRenderHandler,
                     public CefRequestHandler,
                     public CefPermissionHandler {
 public:
  Client(std::string url, std::string mode)
      : url_(std::move(url)), mode_(std::move(mode)) {}

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

  // The runner killed the renderer during capture. Wait (bounded) until both
  // providers have ended their streams, then verify and close.
  void OnRenderProcessTerminated(CefRefPtr<CefBrowser> browser,
                                 TerminationStatus, int,
                                 const CefString&) override {
    if (mode_ != "lifetime-renderer-kill" || renderer_killed_) {
      return;
    }
    renderer_killed_ = true;
    std::cout << "ALLOY_CAMERA_RENDERER_TERMINATED" << std::endl;
    AwaitEnds(browser, 200);
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    if (mode_ != "unbound" && mode_ != "display-unbound") {
      auto bind = reinterpret_cast<Bind>(
          dlsym(RTLD_DEFAULT, "alloy_test_bind_numbered_camera"));
      control_ = reinterpret_cast<Control>(
          dlsym(RTLD_DEFAULT, "alloy_test_control_numbered_camera"));
      if (!bind || !control_ || !bind(browser->GetIdentifier(), mode_.c_str())) {
        std::cerr << "Verify camera binding failed\n";
        browser->GetHost()->CloseBrowser(true);
        return;
      }
    }
    if (mode_.starts_with("lifetime-") && mode_ != "lifetime-close") {
      const auto bind_mic = reinterpret_cast<BindMic>(
          dlsym(RTLD_DEFAULT, "alloy_test_bind_numbered_microphone"));
      if (!bind_mic || !bind_mic(browser->GetIdentifier(), true)) {
        std::cerr << "Verify microphone binding failed\n";
        browser->GetHost()->CloseBrowser(true);
        return;
      }
    }
    browser->GetHost()->SetFocus(true);
    browser->GetMainFrame()->LoadURL(url_);
  }

  void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                   ErrorCode code, const CefString&,
                   const CefString& failed_url) override {
    if (frame->IsMain() && code == ERR_ABORTED &&
        failed_url.ToString().ends_with("/m8/pending-navigation")) {
      frame->ExecuteJavaScript("window.navigationCancelled()", url_, 0);
    }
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
    const std::string text = message.ToString();
    std::string_view command(text);
    if (!command.starts_with("ALLOY_CAMERA_"))
      return false;
    command.remove_prefix(sizeof("ALLOY_CAMERA_") - 1);
    std::cout << text << std::endl;
    if (command == "DISPLAY_READY") {
      CefMouseEvent click;
      click.x = 24;
      click.y = 24;
      browser->GetHost()->SendMouseClickEvent(click, MBT_LEFT, false, 1);
      browser->GetHost()->SendMouseClickEvent(click, MBT_LEFT, true, 1);
    } else if (command == "NAVIGATE") {
      const auto next = url_.substr(0, url_.find('?')) + "?mode=after-navigation";
      browser->GetMainFrame()->LoadURL(next);
    } else if (command == "LIFETIME_NAVIGATE") {
      const auto next = url_.substr(0, url_.find('?')) + "?mode=lifetime-after";
      browser->GetMainFrame()->LoadURL(next);
    } else if (command == "PENDING_NAVIGATE") {
      browser->GetMainFrame()->LoadURL(
          url_.substr(0, url_.rfind('/')) + "/m8/pending-navigation");
    } else if (command == "CANCEL_NAVIGATE") {
      browser->StopLoad();
    } else if (command.starts_with("RESULT ")) {
      passed_ = !cef_called_ && command.starts_with("RESULT PASS ") &&
                (!control_ || control_(browser->GetIdentifier(), "VERIFY"));
      browser->GetHost()->CloseBrowser(true);
    } else if (!control_ || !control_(browser->GetIdentifier(),
                                      std::string(command).c_str())) {
      std::cerr << "Camera control failed: " << command << '\n';
      browser->GetHost()->CloseBrowser(true);
    } else if (command == "SUBMIT_MUTED") {
      browser->GetMainFrame()->ExecuteJavaScript(
          "window.cameraMutedFrameSubmitted()", url_, 0);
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

  void AwaitEnds(CefRefPtr<CefBrowser> browser, int attempts) {
    const auto mic_ended = reinterpret_cast<Ended>(
        dlsym(RTLD_DEFAULT, "alloy_test_numbered_microphone_ends"));
    const bool ended = control_ && mic_ended &&
                       control_(browser->GetIdentifier(), "ENDED") &&
                       mic_ended(browser->GetIdentifier()) == 1;
    if (ended || attempts == 0) {
      passed_ = ended && !cef_called_ &&
                control_(browser->GetIdentifier(), "VERIFY");
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    CefPostDelayedTask(TID_UI, new AwaitTask(this, browser, attempts - 1), 50);
  }

 private:
  const std::string url_;
  const std::string mode_;
  Control control_ = nullptr;
  bool cef_called_ = false;
  bool passed_ = false;
  bool renderer_killed_ = false;
  IMPLEMENT_REFCOUNTING(Client);

  class AwaitTask final : public CefTask {
   public:
    AwaitTask(CefRefPtr<Client> client, CefRefPtr<CefBrowser> browser,
              int attempts)
        : client_(client), browser_(browser), attempts_(attempts) {}
    void Execute() override { client_->AwaitEnds(browser_, attempts_); }

   private:
    const CefRefPtr<Client> client_;
    const CefRefPtr<CefBrowser> browser_;
    const int attempts_;
    IMPLEMENT_REFCOUNTING(AwaitTask);
  };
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
