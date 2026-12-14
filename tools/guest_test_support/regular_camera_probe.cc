// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#include "include/cef_app.h"
#include "capture_fixture.h"
#include "include/cef_client.h"
#include "include/cef_load_handler.h"
#include "include/cef_request_handler.h"
#include "include/cef_task.h"

namespace {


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
    alloy_fixture::WriteLine("ALLOY_CAMERA_RENDERER_TERMINATED");
    AwaitEnds(browser, 200);
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    if (mode_ != "unbound" && mode_ != "display-unbound") {
      auto options = alloy_fixture::CameraProbeOptions(mode_);
      // Lifetime modes also capture a microphone, through the same binding.
      if (mode_.starts_with("lifetime-") && mode_ != "lifetime-close") {
        options.microphone_allow = true;
        options.microphone_receipts = true;
      }
      if (!alloy_fixture::ReboundMode(mode_).empty()) {
        // After the binding's OnUnbound, bind the view again on the UI thread.
        CefRefPtr<Client> self(this);
        options.after_unbound = [self, browser] {
          CefPostTask(TID_UI, new RebindTask(self, browser));
        };
      }
      fixture_ = new alloy_fixture::NumberedCapture(std::move(options));
      if (!fixture_->Attach(AlloyCaptureBindBrowser(browser, fixture_))) {
        std::cerr << "Camera binding failed\n";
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
    alloy_fixture::WriteLine(text);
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
                (!fixture_ || Control("VERIFY"));
      browser->GetHost()->CloseBrowser(true);
    } else if (!fixture_ || !Control(std::string(command).c_str())) {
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
    const bool ended = Control("ENDED") && fixture_->microphone_ends() == 1;
    if (ended || attempts == 0) {
      passed_ = ended && !cef_called_ &&
                Control("VERIFY");
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    CefPostDelayedTask(TID_UI, new AwaitTask(this, browser, attempts - 1), 50);
  }

  // The unbind cases: a new fixture binds the view once the first binding
  // ended (Clarification 8); the page then captures from it.
  void Rebind(CefRefPtr<CefBrowser> browser) {
    fixture_ = new alloy_fixture::NumberedCapture(
        alloy_fixture::CameraProbeOptions(alloy_fixture::ReboundMode(mode_)));
    if (!fixture_->Attach(AlloyCaptureBindBrowser(browser, fixture_))) {
      std::cerr << "Camera rebind failed\n";
      browser->GetHost()->CloseBrowser(true);
    }
  }

 private:
  const std::string url_;
  const std::string mode_;
  CefRefPtr<alloy_fixture::NumberedCapture> fixture_;
  bool Control(const char* action) { return fixture_ && fixture_->Control(action); }
  bool cef_called_ = false;
  bool passed_ = false;
  bool renderer_killed_ = false;
  IMPLEMENT_REFCOUNTING(Client);

  class RebindTask final : public CefTask {
   public:
    RebindTask(CefRefPtr<Client> client, CefRefPtr<CefBrowser> browser)
        : client_(client), browser_(browser) {}
    void Execute() override { client_->Rebind(browser_); }

   private:
    const CefRefPtr<Client> client_;
    const CefRefPtr<CefBrowser> browser_;
    IMPLEMENT_REFCOUNTING(RebindTask);
  };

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
