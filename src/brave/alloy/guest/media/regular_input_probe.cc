// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Regular OSR lane of the input parity check. The guest and regular apps use
// exactly the same Wayland callbacks, raw-event construction and SDK Feed.
#include "brave/alloy/guest/media/reference_input.h"
#include "include/cef_api_hash.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_task.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>

namespace {
using namespace alloy::reference;

uint64_t NowUs() {
  using namespace std::chrono;
  return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

class Task final : public CefTask {
 public:
  explicit Task(std::function<void()> run) : run_(std::move(run)) {}
  void Execute() override { run_(); }
 private:
  std::function<void()> run_;
  IMPLEMENT_REFCOUNTING(Task);
};

class Client final : public CefClient, public CefLifeSpanHandler,
                     public CefLoadHandler, public CefRenderHandler,
                     public CefDisplayHandler {
 public:
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t,
                       const CefString& message, const CefString&, int) override {
    const auto text = message.ToString();
    if (!text.starts_with("ALLOY_INPUT_PAGE ")) return false;
    // Keep page receipts a record stream even when WAYLAND_DEBUG is enabled.
    page_events_ << text << '\n' << std::flush;
    return true;
  }
  void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int status) override {
    if (frame->IsMain()) std::cerr << "fixture load status: " << status << '\n';
  }
  void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, ErrorCode error,
                   const CefString& text, const CefString& url) override {
    if (frame->IsMain()) std::cerr << "fixture load error: " << error << ' ' << text.ToString()
                                 << " for " << url.ToString() << '\n';
  }
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    host_ = browser->GetHost();
  }
  void OnLoadStart(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                   TransitionType) override {
    if (frame->IsMain()) Retire();
  }
  void OnPopupShow(CefRefPtr<CefBrowser>, bool) override { Retire(); }
  void OnPopupSize(CefRefPtr<CefBrowser>, const CefRect&) override { Retire(); }
  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override { rect = rect_; }
  void OnPaint(CefRefPtr<CefBrowser> browser, PaintElementType type,
               const RectList&, const void* pixels, int width, int height) override {
    if (type != PET_VIEW || width != rect_.width || height != rect_.height) return;
    auto picture = std::make_shared<WindowPicture>();
    auto* bgra = static_cast<const uint8_t*>(pixels);
    picture->pixels = std::make_shared<const std::vector<uint8_t>>(bgra, bgra + width * height * 4);
    picture->width = width; picture->height = height; picture->stride = width * 4;
    picture->document = 1; picture->generation = generation_;
    picture->reference_us = NowUs();
    {
      std::lock_guard lock(mutex_);
      if (!target_) target_ = AlloyCreateBrowserInputTarget(browser->GetHost(), rect_);
      picture_ = std::move(picture);
    }
    wake_();
  }
  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    Retire(); host_ = nullptr;
    std::lock_guard lock(mutex_);
    closed_ = true;
    finished_.notify_all();
  }
  void Close() {
    CefPostTask(TID_UI, new Task([self = CefRefPtr<Client>(this)] {
      if (self->host_) { self->Retire(); self->host_->CloseBrowser(true); }
    }));
  }
  void Resize(int width, int height) {
    CefPostTask(TID_UI, new Task([self = CefRefPtr<Client>(this), width, height] {
      if (!self->host_ || (self->rect_.width == width && self->rect_.height == height)) return;
      self->Retire();
      self->rect_.width = width; self->rect_.height = height;
      self->host_->WasResized();
    }));
  }
  void WaitClosed() {
    std::unique_lock lock(mutex_);
    finished_.wait(lock, [&] { return closed_; });
  }
  std::shared_ptr<const WindowPicture> Select(uint64_t) {
    std::lock_guard lock(mutex_);
    return picture_;
  }
  CefRefPtr<AlloyInputTarget> Target(uint64_t generation) {
    std::lock_guard lock(mutex_);
    return picture_ && picture_->generation == generation ? target_ : nullptr;
  }
  Client(std::function<void()> wake, const std::string& scratch)
      : wake_(std::move(wake)), page_events_(scratch + "/page-console.log") {}
 private:
  void Retire() {
    CefRefPtr<AlloyInputTarget> target;
    {
      std::lock_guard lock(mutex_);
      target = std::move(target_);
      picture_.reset();
    }
    if (target) target->Retire();
    ++generation_;
  }
  CefRefPtr<CefBrowserHost> host_;  // CEF UI.
  CefRect rect_{0, 0, 1920, 1080};
  uint64_t generation_ = 1;
  std::mutex mutex_;
  std::condition_variable finished_;
  bool closed_ = false;
  CefRefPtr<AlloyInputTarget> target_;
  std::shared_ptr<const WindowPicture> picture_;
  const std::function<void()> wake_;
  std::ofstream page_events_;
  IMPLEMENT_REFCOUNTING(Client);
};
}  // namespace

int main(int argc, char** argv) {
  // Chromium's Linux process-title initialization may reuse the argv storage.
  const std::string url = argc >= 3 ? argv[1] : "";
  const std::string scratch = argc >= 3 ? argv[2] : "";
  CefMainArgs args(argc, argv);
  if (int child = CefExecuteProcess(args, nullptr, nullptr); child >= 0) return child;
  if (argc < 3) return 2;
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::strcmp(hash, CEF_API_HASH_PLATFORM)) return 125;
  CefSettings settings;
  settings.multi_threaded_message_loop = true;
  settings.windowless_rendering_enabled = true;
  CefString(&settings.root_cache_path) = scratch + "/cef-cache";
  if (!CefInitialize(args, settings, nullptr, nullptr)) return 1;
  WaylandWindow window;
  CefRefPtr<Client> client = new Client([&] { window.Wake(); }, scratch);
  CefWindowInfo info; info.SetAsWindowless(kNullWindowHandle);
  info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
  if (!CefBrowserHost::CreateBrowser(info, client, url, CefBrowserSettings{}, nullptr, nullptr)) {
    CefShutdown(); return 1;
  }
  auto seat = AlloyCreateInputSeat();
  auto interactive = std::make_shared<InteractiveWindow>();
  interactive->input = [&](const WindowInput& e) -> uint64_t {
    auto raw = MakeRawInput(e);
    auto result = raw ? seat->Feed(client->Target(e.generation), raw) : nullptr;
    return result && result->GetStatus() == 2;
  };
  interactive->repeat_deadline = [&] { return seat->GetRepeatDeadlineUs(); };
  // Match the guest's initial DIP fixture size on the smaller virtual output.
  interactive->resize = [&](int w, int h) { client->Resize(w * 2, h * 2); };
  const bool ok = window.Run(scratch, NowUs, [&](uint64_t t) { return client->Select(t); },
      [](const WindowPicture&, const WindowPresentation&) {},
      [](const std::string& name, const std::string& fields) {
        std::cout << "OSR_INPUT {\"event\":\"" << name << '"' << fields << "}\n" << std::flush;
      }, [] { return false; }, {}, interactive);
  client->Close();
  client->WaitClosed();
  client = nullptr;
  CefShutdown();
  return ok ? 0 : 1;
}
