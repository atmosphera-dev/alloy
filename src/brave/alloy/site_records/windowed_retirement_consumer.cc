// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Real SDK consumer with on-screen windows: what a user sees after a site's
// record is deleted. No Chromium-internal types cross the SDK boundary.
#include "include/alloy/alloy_profile.h"
#include "include/alloy/alloy_request_context.h"
#include "include/base/cef_callback.h"
#include "include/cef_api_hash.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_stream.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_stream_resource_handler.h"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>

namespace {
constexpr char kPassword[] = "WINDOWED_RETIREMENT_PASSWORD";
constexpr char kRetired[] = "http://alpha.test/";
constexpr char kKept[] = "http://beta.test/";

void Check(bool value, const char* message) {
  if (!value) { std::fprintf(stderr, "WINDOWED_FAIL %s\n", message); std::abort(); }
}
void Event(const char* name) { std::printf("WINDOWED_EVENT %s\n", name); }

// Asks the X server, not CEF: a window the user can still see counts as open.
bool WindowOpen(CefWindowHandle handle) {
  Check(handle != 0, "native window handle");
  const std::string command = "xwininfo -id " + std::to_string(handle) + " >/dev/null 2>&1";
  return std::system(command.c_str()) == 0;
}

class ContextReply final : public AlloyRequestContextCallback {
 public:
  using Done = std::function<void(alloy_site_settings_result_t, CefRefPtr<CefRequestContext>)>;
  explicit ContextReply(Done done) : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result, CefRefPtr<CefRequestContext> context) override {
    done_(result, context);
  }
 private:
  const Done done_;
  IMPLEMENT_REFCOUNTING(ContextReply);
};
class DeleteReply final : public AlloyRecordDeletionCallback {
 public:
  using Done = std::function<void(alloy_site_settings_result_t, bool)>;
  explicit DeleteReply(Done done) : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result, bool pending) override { done_(result, pending); }
 private:
  const Done done_;
  IMPLEMENT_REFCOUNTING(DeleteReply);
};
class LockReply final : public AlloyProfileLockCallback {
 public:
  explicit LockReply(std::function<void(alloy_site_settings_result_t)> done) : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result) override { done_(result); }
 private:
  const std::function<void(alloy_site_settings_result_t)> done_;
  IMPLEMENT_REFCOUNTING(LockReply);
};

class ViewDelegate final : public CefBrowserViewDelegate {
 public:
  cef_runtime_style_t GetBrowserRuntimeStyle() override { return CEF_RUNTIME_STYLE_ALLOY; }
 private:
  IMPLEMENT_REFCOUNTING(ViewDelegate);
};

// One browser in one on-screen window. `claims_window` is the embedder's
// DoClose answer: true refuses the close and keeps the window for itself.
class Site final : public CefClient, public CefLifeSpanHandler, public CefLoadHandler,
                   public CefRequestHandler, public CefResourceRequestHandler,
                   public CefWindowDelegate {
 public:
  Site(std::string url, bool views, bool claims_window, std::function<void()> loaded)
      : url_(std::move(url)), views_(views), claims_window_(claims_window), loaded_(std::move(loaded)) {}

  void Open(CefRefPtr<CefRequestContext> context) {
    CefBrowserSettings settings;
    if (views_) {
      view_ = CefBrowserView::CreateBrowserView(this, url_, settings, nullptr, context,
                                                 new ViewDelegate);
      CefWindow::CreateTopLevelWindow(this);
      return;
    }
    CefWindowInfo info;
    info.SetAsChild(0, CefRect(0, 0, 500, 400));
    info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
    Check(CefBrowserHost::CreateBrowser(info, this, url_, settings, nullptr, context), "windowed browser");
  }
  // The view first, its window later: the embedder may take its time in between.
  void Prepare(CefRefPtr<CefRequestContext> context) {
    view_ = CefBrowserView::CreateBrowserView(this, url_, CefBrowserSettings(), nullptr, context, new ViewDelegate);
    Check(!!view_, "view prepared");
  }
  void ShowPrepared() {
    CefWindow::CreateTopLevelWindow(this);
    Check(window_ && view_ && !view_->GetBrowser() && !browser_, "no browser in an ended context");
    window_->Close();
  }
  bool window_gone() const { return !window_; }
  void ReleaseWindow() { claims_window_ = false; }
  void CloseOwnWindow() { Check(!!window_, "embedder window retained"); window_->Close(); }
  void ReleaseObjects() { browser_ = nullptr; view_ = nullptr; window_ = nullptr; }
  bool closed() const { return closed_; }
  bool ready() const { return ready_; }
  int close_requests() const { return close_requests_; }
  CefWindowHandle handle() const { return handle_; }
  CefRefPtr<CefBrowser> browser() const { return browser_; }

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
  CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
      CefRefPtr<CefRequest>, bool, bool, const CefString&, bool&) override { return this; }
  CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
      CefRefPtr<CefRequest>) override {
    static char body[] = "<!doctype html><title>windowed</title><body>windowed</body>";
    return new CefStreamResourceHandler("text/html",
        CefStreamReader::CreateForData(body, sizeof(body) - 1));
  }
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override { browser_ = browser; }
  bool DoClose(CefRefPtr<CefBrowser>) override { ++close_requests_; return claims_window_; }
  void OnBeforeClose(CefRefPtr<CefBrowser>) override { closed_ = true; }
  void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int) override {
    if (!frame->IsMain() || ready_) return;
    ready_ = true;
    handle_ = views_ ? window_->GetWindowHandle() : browser->GetHost()->GetWindowHandle();
    loaded_();
  }

  void OnWindowCreated(CefRefPtr<CefWindow> window) override {
    window_ = window;
    window->AddChildView(view_);
    window->Show();
  }
  void OnWindowDestroyed(CefRefPtr<CefWindow>) override { window_ = nullptr; view_ = nullptr; }
  // The documented CEF pattern: the window waits for its browser.
  bool CanClose(CefRefPtr<CefWindow>) override {
    auto browser = view_ ? view_->GetBrowser() : nullptr;
    return !browser || browser->GetHost()->TryCloseBrowser();
  }
  CefSize GetPreferredSize(CefRefPtr<CefView>) override { return CefSize(500, 400); }
  cef_runtime_style_t GetWindowRuntimeStyle() override { return CEF_RUNTIME_STYLE_ALLOY; }

 private:
  const std::string url_;
  const bool views_;
  bool claims_window_;
  const std::function<void()> loaded_;
  CefRefPtr<CefBrowser> browser_;
  CefRefPtr<CefBrowserView> view_;
  CefRefPtr<CefWindow> window_;
  CefWindowHandle handle_ = 0;
  bool ready_ = false, closed_ = false;
  int close_requests_ = 0;
  IMPLEMENT_REFCOUNTING(Site);
};

class Consumer final : public CefApp, public CefBrowserProcessHandler {
 public:
  Consumer(const std::string& path, bool views, bool claims_window)
      : views_(views), claims_window_(claims_window), profile_(AlloyCreateProfile(path, kPassword)) {
    Check(!!profile_, "profile created");
  }
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  void OnContextInitialized() override {
    Check(AlloyCreateEncryptedRequestContext(profile_, nullptr, new ContextReply(
        [self = CefRefPtr<Consumer>(this)](auto result, auto context) {
          Check(result == ALLOY_SETTINGS_OK && context, "encrypted context created");
          self->context_ = context;
          auto loaded = [self] { self->Loaded(); };
          self->retired_ = new Site(kRetired, self->views_, self->claims_window_, loaded);
          self->kept_ = new Site(kKept, self->views_, self->claims_window_, loaded);
          self->retired_->Open(context);
          self->kept_->Open(context);
        })), "encrypted creation queued");
  }
  void ReleaseRuntime() {
    retired_ = nullptr; kept_ = nullptr; context_ = nullptr;
    std::thread release([profile = std::move(profile_)]() mutable { profile = nullptr; });
    release.join();
  }

 private:
  void After(int milliseconds, std::function<void()> work) {
    CefPostDelayedTask(TID_UI, CefCreateClosureTask(base::BindOnce(
        [](std::function<void()> work) { work(); }, std::move(work))), milliseconds);
  }
  void WaitUntil(std::function<bool()> ready, const char* what, std::function<void()> next, int attempts = 200) {
    if (ready()) { next(); return; }
    Check(attempts > 0, what);
    After(100, [self = CefRefPtr<Consumer>(this), ready, what, next, attempts] {
      self->WaitUntil(ready, what, next, attempts - 1);
    });
  }
  void Loaded() {
    if (!retired_->ready() || !kept_->ready()) return;
    WaitUntil([this] { return WindowOpen(retired_->handle()) && WindowOpen(kept_->handle()); },
              "both windows on screen", [self = CefRefPtr<Consumer>(this)] {
      Event("windows-open");
      if (!self->claims_window_) { self->Delete(); return; }
      // Positive control: this embedder really does refuse an ordinary close.
      self->retired_->browser()->GetHost()->CloseBrowser(true);
      self->WaitUntil([self] { return self->retired_->close_requests() == 1; }, "ordinary close asked DoClose",
          [self] { self->After(500, [self] {
            Check(!self->retired_->closed() && WindowOpen(self->retired_->handle()), "ordinary close refused");
            Event("ordinary-close-refused");
            self->Delete();
          }); });
    });
  }
  void Delete() {
    const int before = retired_->close_requests();
    Check(profile_->DeleteSiteRecord(kRetired, new DeleteReply(
        [self = CefRefPtr<Consumer>(this), before](auto result, bool pending) {
          Check(result == ALLOY_SETTINGS_OK && !pending, "site deletion completed");
          Check(self->retired_->closed(), "page destroyed before deletion completed");
          Event("deleted");
          self->expected_close_requests_ = before + (self->views_ ? 1 : 0);
          self->Deleted();
        })), "site deletion queued");
  }
  void Deleted() {
    if (views_ && claims_window_) {
      After(1000, [self = CefRefPtr<Consumer>(this)] {
        Check(WindowOpen(self->retired_->handle()), "embedder window kept");
        Event("embedder-window-kept");
        self->retired_->CloseOwnWindow();
        self->WindowGone();
      });
      return;
    }
    WindowGone();
  }
  void WindowGone() {
    WaitUntil([this] { return !WindowOpen(retired_->handle()); }, "window of the deleted site closed",
              [self = CefRefPtr<Consumer>(this)] {
      Event("window-closed");
      // Only a Views window is the embedder's own; only there is it asked.
      Check(self->retired_->close_requests() == self->expected_close_requests_, "DoClose asked only about a Views window");
      Check(!self->kept_->closed() && WindowOpen(self->kept_->handle()), "unrelated window untouched");
      Event("unrelated-window-open");
      self->kept_->ReleaseWindow();
      self->kept_->browser()->GetHost()->CloseBrowser(true);
      self->WaitUntil([self] { return self->kept_->closed() && !WindowOpen(self->kept_->handle()); },
                      "ordinary close", [self] { self->Finish(); });
    });
  }
  void Finish() {
    retired_->ReleaseObjects(); kept_->ReleaseObjects();
    CefRefPtr<Site> late = new Site(kKept, true, false, [] {});
    if (views_) late->Prepare(context_);
    Check(profile_->LockAsync(new LockReply([self = CefRefPtr<Consumer>(this), late](auto result) {
      Check(result == ALLOY_SETTINGS_OK, "profile locked");
      if (!self->views_) { CefQuitMessageLoop(); return; }
      late->ShowPrepared();
      self->WaitUntil([late] { return late->window_gone(); }, "window of an ended context closes", [late] {
        late->ReleaseObjects();
        Event("late-window-stays-empty");
        CefQuitMessageLoop();
      });
    })), "lock queued");
  }

  const bool views_, claims_window_;
  CefRefPtr<AlloyProfile> profile_;
  CefRefPtr<CefRequestContext> context_;
  CefRefPtr<Site> retired_, kept_;
  int expected_close_requests_ = 0;
  IMPLEMENT_REFCOUNTING(Consumer);
};
}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  Check(cef_api_hash(CEF_API_VERSION, 0) != nullptr, "experimental API hash");
  CefMainArgs args(argc, argv);
  const int child = CefExecuteProcess(args, nullptr, nullptr);
  if (child >= 0) return child;
  const char* path = std::getenv("ALLOY_WINDOWED_PROFILE");
  const char* window = std::getenv("ALLOY_WINDOWED_KIND");
  const char* claims = std::getenv("ALLOY_WINDOWED_CLAIMS");
  Check(path && window && claims, "fixture inputs");
  CefRefPtr<Consumer> consumer = new Consumer(path, std::string(window) == "views", std::string(claims) == "1");
  CefSettings settings;
  Check(CefInitialize(args, settings, consumer, nullptr), "CEF initialization");
  CefRunMessageLoop();
  consumer->ReleaseRuntime();
  CefDoMessageLoopWork();
  CefShutdown();
  consumer = nullptr;
  std::puts("PASS windowed-retirement-consumer");
  return 0;
}
