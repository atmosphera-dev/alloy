// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "brave/alloy/guest/integration/sdk_files.h"
#include "capture_fixture.h"
#include "include/alloy/alloy_guest_session.h"
#include "include/alloy/alloy_request_context.h"
#include "include/cef_api_hash.h"
#include "include/cef_app.h"
#include "include/cef_parser.h"

namespace {
constexpr char kPassword[] = "synthetic-M9-acceptance-key";
constexpr char kSite[] = "https://combined-site-record.test/";
constexpr char kEmbed[] = "combined-embedded-record.test";

void Event(const std::string& name, const std::string& kind,
           CefRefPtr<CefDictionaryValue> data = nullptr) {
  if (!data) data = CefDictionaryValue::Create();
  data->SetString("name", name);
  data->SetString("event", kind);
  auto value = CefValue::Create();
  value->SetDictionary(data);
  alloy_fixture::WriteLine("GUEST_EVENT " +
                           CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString());
}

void Outcome(const std::string& name, const std::string& kind, bool ok) {
  auto data = CefDictionaryValue::Create();
  data->SetBool("ok", ok);
  Event(name, kind, data);
}

class Guest final : public AlloyGuestSessionHandler,
                    public AlloyGuestViewHandler,
                    public AlloyGuestStreamHandler,
                    public AlloyGuestIntegrationHandler {
 public:
  explicit Guest(std::string name)
      : name_(std::move(name)),
        files_([name = name_](const char* kind, CefRefPtr<CefDictionaryValue> data) {
          Event(name, kind, data);
        }) {}

  bool Start() {
    auto settings = AlloyCreateGuestSettings(name_, "keep", "data-writes-denied",
                                             false, "");
    auto session = AlloyStartGuestSession(settings, this);
    std::lock_guard lock(mutex_);
    if (!closed_) session_ = session;
    return !!session;
  }

  void OnPrepared(CefRefPtr<AlloyGuestSession> session,
                  CefRefPtr<AlloyGuestProtection> protection,
                  CefRefPtr<AlloyGuestCapabilities> capabilities) override {
    auto data = CefDictionaryValue::Create();
    data->SetString("filesystem", protection->GetFilesystem());
    data->SetString("sandbox", protection->GetSandbox());
    data->SetString("scratch", protection->GetScratchBacking());
    data->SetString("limits", protection->GetLimits());
    data->SetString("id", session->GetId());
    Event(name_, "prepared", data);
    if (protection->GetFilesystem() != "data-writes-denied" ||
        !capabilities->IsAvailable("stream") || !capabilities->IsAvailable("integration") ||
        !capabilities->IsAvailable("capture") || !session->Accept()) {
      Outcome(name_, "admitted", false);
      session->Close();
    }
  }

  void OnStateChanged(CefRefPtr<AlloyGuestSession> session,
                      const CefString& state) override {
    if (state == "ACTIVE")
      Outcome(name_, "create-queued", session->CreateView(640, 480, this));
  }

  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    {
      std::lock_guard lock(mutex_);
      session_ = nullptr;
      view_ = nullptr;
      closed_ = true;
    }
    auto data = CefDictionaryValue::Create();
    data->SetString("reason", reason);
    Event(name_, "closed", data);
  }

  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    auto stream = view->GetStream();
    auto integration = view->GetIntegration();
    const bool ok = stream && stream->Start(this, 2, 8 * 1024 * 1024) &&
                    stream->Configure(640, 480, 1, 30) &&
                    integration && integration->Start(this);
    {
      std::lock_guard lock(mutex_);
      view_ = std::move(view);
    }
    Outcome(name_, "view-ready", ok);
  }

  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t document,
                      const CefString& title) override {
    auto data = CefDictionaryValue::Create();
    data->SetString("document", std::to_string(document));
    data->SetString("title", title);
    Event(name_, "title", data);
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t request,
                            uint64_t document, int status) override {
    auto data = CefDictionaryValue::Create();
    data->SetString("document", std::to_string(document));
    data->SetString("request", std::to_string(request));
    data->SetInt("status", status);
    Event(name_, "load", data);
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString&) override {}
  void OnConfigured(uint64_t generation, int, int, double) override {
    auto data = CefDictionaryValue::Create();
    data->SetString("generation", std::to_string(generation));
    Event(name_, "configured", data);
  }

  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    const auto document = frame->GetDocumentId();
    if (frame->GetSurface() || !document) return;
    uint8_t pixels[4] = {};
    const auto read = frame->ReadPixels(pixels, sizeof(pixels), 0);
    // Only the page fixture's mode-specific paint counts, not a blank lease.
    const bool memory = name_ == "memory";
    if (read != sizeof(pixels) || pixels[3] != 255 ||
        pixels[memory ? 2 : 0] != 255 || pixels[memory ? 0 : 2] != 0 || pixels[1] != 0)
      return;
    if (document != painted_document_) {
      painted_document_ = document;
      painted_frames_ = 0;
    }
    if (++painted_frames_ > 2) return;
    auto data = CefDictionaryValue::Create();
    data->SetString("document", std::to_string(document));
    data->SetString("generation", std::to_string(frame->GetGeneration()));
    data->SetInt("observed", painted_frames_);
    Event(name_, "painted", data);
  }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction>) override {}
  void OnPopup(bool, const CefRect&, uint64_t) override {}
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup> popup, const CefString&,
                    const CefString&, int, bool, const CefRect&) override { popup->Deny(); }
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnCursor(int, CefRefPtr<CefBinaryValue>, int, int, int, int, double, uint64_t) override {}
  void OnImeBounds(const CefRange&, const std::vector<CefRect>&, uint64_t) override {}
  void OnUnavailable() override { Event(name_, "extension-unavailable"); }
  void OnClosed() override {}
  void OnDownloadProgress(const CefString&, const CefString&, int64_t, int64_t) override {}
  void OnFileSelection(CefRefPtr<AlloyGuestFileSelection> request) override {
    files_.Select(request);
  }
  void OnRequestEnded(uint64_t id, const CefString&) override { files_.Ended(id); }
  void OnClipboardRequest(CefRefPtr<AlloyGuestClipboardRequest> request) override {
    request->Deny();
  }
  void OnMenuRequest(CefRefPtr<AlloyGuestMenuRequest> request) override {
    request->Cancel("combined-proof", 0);
  }
  void OnDragRequest(CefRefPtr<AlloyGuestDragRequest>) override {}
  void OnFullscreenRequest(CefRefPtr<AlloyGuestFullscreenRequest> request) override {
    request->Decide(false, "combined-proof", 0);
  }
  void OnFullscreenChanged(uint64_t, uint64_t, bool) override {}
  void OnDragOperationChanged(int, uint64_t) override {}

  void Close() {
    CefRefPtr<AlloyGuestSession> session;
    {
      std::lock_guard lock(mutex_);
      session = session_;
    }
    if (session) session->Close();
  }

  bool closed() const { return closed_; }

  bool Command(const std::string& op, std::istringstream& input) {
    CefRefPtr<AlloyGuestView> view;
    {
      std::lock_guard lock(mutex_);
      view = view_;
    }
    if (op == "close") {
      Close();
      return true;
    }
    if (!view) return false;
    if (op == "navigate") {
      std::string url;
      input >> url;
      auto data = CefDictionaryValue::Create();
      auto request = view->Navigate(url);
      data->SetString("request", std::to_string(request));
      Event(name_, "navigate-queued", data);
      return request != 0;
    }
    if (op == "bind") {
      std::string decision;
      input >> decision;
      auto fixture = CefRefPtr<alloy_fixture::NumberedCapture>(
          new alloy_fixture::NumberedCapture({.microphone_allow = decision == "allow",
                                              .microphone_receipts = true}));
      const bool ok = fixture->Attach(AlloyCaptureBindGuestView(view, fixture));
      Outcome(name_, "bound", ok);
      return ok;
    }
    if (op == "click") {
      uint64_t document = 0, generation = 0;
      input >> document >> generation;
      auto stream = view->GetStream();
      return stream && stream->SendFocus("app", document, generation, true, 1) &&
             stream->SendPointer("app", document, generation, 0, 24, 24, "down", 0, 1, 0, 2) &&
             stream->SendPointer("app", document, generation, 0, 24, 24, "up", 0, 1, 0, 3);
    }
    return false;
  }

 private:
  const std::string name_;
  SyntheticGuestFiles files_;
  std::mutex mutex_;
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  std::atomic<bool> closed_{false};
  uint64_t painted_document_ = 0;
  int painted_frames_ = 0;
  IMPLEMENT_REFCOUNTING(Guest);
};

class ContextReady final : public AlloyRequestContextCallback {
 public:
  void OnComplete(alloy_site_settings_result_t result,
                  CefRefPtr<CefRequestContext> context) override {
    context_ = result == ALLOY_SETTINGS_OK ? std::move(context) : nullptr;
    done_ = true;
  }
  bool done_ = false;
  CefRefPtr<CefRequestContext> context_;
 private:
  IMPLEMENT_REFCOUNTING(ContextReady);
};

class SettingsReady final : public AlloySiteSettingsCallback {
 public:
  explicit SettingsReady(std::string op) : op_(std::move(op)) {}
  void OnComplete(alloy_site_settings_result_t result,
                  const std::vector<CefString>& domains) override {
    auto data = CefDictionaryValue::Create();
    data->SetBool("ok", result == ALLOY_SETTINGS_OK);
    data->SetBool("cancelled", result == ALLOY_SETTINGS_CANCELLED);
    data->SetBool("expected", domains == std::vector<CefString>{kEmbed});
    data->SetBool("empty", domains.empty());
    Event("app", op_, data);
  }
 private:
  const std::string op_;
  IMPLEMENT_REFCOUNTING(SettingsReady);
};

class Locked final : public AlloyProfileLockCallback {
 public:
  explicit Locked(CefRefPtr<AlloyProfile> profile) : profile_(std::move(profile)) {}
  void OnComplete(alloy_site_settings_result_t result) override {
    Outcome("app", "locked", result == ALLOY_SETTINGS_OK &&
                            profile_->GetState() == ALLOY_PROFILE_LOCKED);
  }
 private:
  const CefRefPtr<AlloyProfile> profile_;
  IMPLEMENT_REFCOUNTING(Locked);
};

class Deleted final : public AlloyRecordDeletionCallback {
 public:
  void OnComplete(alloy_site_settings_result_t result, bool files_pending) override {
    Outcome("app", "deleted", result == ALLOY_SETTINGS_OK && !files_pending);
  }
 private:
  IMPLEMENT_REFCOUNTING(Deleted);
};

class AppReady final : public CefApp, public CefBrowserProcessHandler {
 public:
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  void OnContextInitialized() override { ready = true; }
  bool ready = false;
 private:
  IMPLEMENT_REFCOUNTING(AppReady);
};

class App {
 public:
  explicit App(CefRefPtr<AlloyProfile> profile) : profile_(std::move(profile)) {}

  bool OpenContext() {
    CefRefPtr<ContextReady> callback = new ContextReady;
    if (!AlloyCreateEncryptedRequestContext(profile_, nullptr, callback)) return false;
    while (!callback->done_) CefDoMessageLoopWork();
    context_ = callback->context_;
    return !!context_;
  }

  bool Command(const std::string& op) {
    if (op == "write")
      return AlloySetFirstPartyEmbeds(context_, kSite, {std::string("https://") + kEmbed + "/"},
                                      new SettingsReady(op));
    if (op == "read") return AlloyGetFirstPartyEmbeds(context_, kSite, new SettingsReady(op));
    if (op == "lock") return profile_->LockAsync(new Locked(profile_));
    if (op == "unlock") {
      std::atomic<bool> done = false;
      bool unlocked = false;
      std::thread worker([&] {
        unlocked = profile_->UnlockWithPassword(kPassword);
        done = true;
      });
      while (!done) CefDoMessageLoopWork();
      worker.join();
      Outcome("app", "unlocked", unlocked && OpenContext());
      return !!context_ && unlocked;
    }
    if (op == "delete") return profile_->DeleteSiteRecord(kSite, new Deleted);
    return false;
  }

 private:
  const CefRefPtr<AlloyProfile> profile_;
  CefRefPtr<CefRequestContext> context_;
};

bool Run(App& app) {
  if (!app.OpenContext()) return false;
  Outcome("app", "initialized", true);
  std::map<std::string, CefRefPtr<Guest>> guests;
  std::string pending;
  bool quitting = false;
  while (true) {
    CefDoMessageLoopWork();
    if (quitting) {
      if (std::ranges::all_of(guests, [](const auto& pair) { return pair.second->closed(); }))
        return true;
      poll(nullptr, 0, 2);
      continue;
    }
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    if (poll(&fd, 1, 2) <= 0) continue;
    char buffer[4096];
    const auto count = read(fd.fd, buffer, sizeof(buffer));
    if (count > 0) pending.append(buffer, count);
    else pending += "quit\n";
    for (auto end = pending.find('\n'); end != std::string::npos; end = pending.find('\n')) {
      std::istringstream line(pending.substr(0, end));
      pending.erase(0, end + 1);
      std::string op, name;
      line >> op >> name;
      if (op == "quit") {
        for (auto& [id, guest] : guests) guest->Close();
        quitting = true;
        break;
      }
      if (op == "start" && (name == "memory" || name == "stateless") && !guests.contains(name)) {
        CefRefPtr<Guest> guest = new Guest(name);
        if (!guest->Start()) return false;
        guests.emplace(name, std::move(guest));
      } else if (name == "app") {
        if (!app.Command(op)) return false;
      } else {
        auto found = guests.find(name);
        if (found == guests.end() || !found->second->Command(op, line)) return false;
      }
    }
  }
}
}  // namespace

int main(int argc, char** argv) {
  CefMainArgs args(argc, argv);
  CefRefPtr<AppReady> ready = new AppReady;
  if (int child = CefExecuteProcess(args, ready, nullptr); child >= 0) return child;
  if (argc < 3 || std::string(cef_api_hash(CEF_API_VERSION, 0)) != CEF_API_HASH_PLATFORM)
    return 2;
  CefRefPtr<AlloyProfile> profile;
  std::thread create([&] { profile = AlloyCreateProfile(argv[1], kPassword); });
  create.join();
  if (!profile || profile->GetState() != ALLOY_PROFILE_UNLOCKED) return 1;
  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  CefString(&settings.root_cache_path) = argv[2];
  if (!CefInitialize(args, settings, ready, nullptr)) return 1;
  while (!ready->ready) CefDoMessageLoopWork();
  bool ok = false;
  {
    App app(profile);
    ok = Run(app);
  }
  CefShutdown();
  Event("driver", "finished");
  return ok ? 0 : 1;
}
