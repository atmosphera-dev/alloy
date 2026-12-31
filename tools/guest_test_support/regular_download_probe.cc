// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// An app with regular off-screen views, driven by regular_download_probe.py
// and request_loss_probe.py: one JSON command per input line, one JSON event per output line.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "include/alloy/alloy_app_network.h"
#include "include/alloy/alloy_clipboard.h"
#include "include/alloy/alloy_profile.h"
#include "include/alloy/alloy_request_context.h"
#include "include/alloy/alloy_status.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_context_menu_handler.h"
#include "include/cef_dialog_handler.h"
#include "include/cef_download_handler.h"
#include "include/cef_parser.h"
#include "include/cef_permission_handler.h"
#include "include/cef_preference.h"
#include "include/cef_request_handler.h"
#include "include/cef_resource_request_handler.h"
#include "include/cef_response_filter.h"
#include "include/cef_string_visitor.h"
#include "include/cef_task.h"
#include "include/wrapper/cef_stream_resource_handler.h"

namespace {

constexpr char kPassword[] = "regular-download-probe";
using Fields = CefRefPtr<CefDictionaryValue>;

class Task final : public CefTask {
 public:
  explicit Task(std::function<void()> work) : work_(std::move(work)) {}
  void Execute() override { work_(); }

 private:
  const std::function<void()> work_;
  IMPLEMENT_REFCOUNTING(Task);
};

Fields Event(const std::string& name, const std::string& subject) {
  auto fields = CefDictionaryValue::Create();
  fields->SetString("event", name);
  fields->SetString("name", subject);
  return fields;
}

void Emit(Fields fields) {
  auto value = CefValue::Create();
  value->SetDictionary(fields);
  std::printf("%s\n", CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString().c_str());
  std::fflush(stdout);
}

void EmitResult(const std::string& name, const std::string& subject, bool ok) {
  auto fields = Event(name, subject);
  fields->SetBool("ok", ok);
  Emit(fields);
}

std::string StateOf(CefRefPtr<CefDownloadItem> item) {
  return item->IsComplete()      ? "complete"
         : item->IsCanceled()    ? "canceled"
         : item->IsInterrupted() ? "interrupted"
                                 : "in-progress";
}

class Source final : public CefStringVisitor {
 public:
  explicit Source(std::string name) : name_(std::move(name)) {}
  void Visit(const CefString& text) override {
    auto fields = Event("source", name_);
    fields->SetString("text", text);
    Emit(fields);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Source);
};

// Hands the body on unchanged.
class CopyFilter final : public CefResponseFilter {
 public:
  bool InitFilter() override { return true; }
  FilterStatus Filter(void* in, size_t in_size, size_t& in_read, void* out,
                      size_t out_size, size_t& out_written) override {
    in_read = out_written = std::min(in_size, out_size);
    if (in_read) std::memcpy(out, in, in_read);
    return in_read < in_size ? RESPONSE_FILTER_NEED_MORE_DATA : RESPONSE_FILTER_DONE;
  }

 private:
  IMPLEMENT_REFCOUNTING(CopyFilter);
};

// Takes part in the requests of a view. The path of a request says how: "held" waits for the
// command "continue", "cookies" and "filtered" ask for the matching filter, "own" is
// answered by the app.
class Requests final : public CefRequestHandler,
                       public CefResourceRequestHandler,
                       public CefCookieAccessFilter {
 public:
  explicit Requests(std::string name) : name_(std::move(name)) {}

  CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest>, bool, bool,
      const CefString&, bool&) override {
    return this;
  }
  CefRefPtr<CefCookieAccessFilter> GetCookieAccessFilter(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request) override {
    if (!Has(request, "cookies")) return nullptr;
    Report("cookie-filter", request);
    return this;
  }
  bool CanSaveCookie(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
                     CefRefPtr<CefResponse>, const CefCookie&) override {
    Report("cookie-save", request);
    return true;
  }
  ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                   CefRefPtr<CefRequest> request,
                                   CefRefPtr<CefCallback> callback) override {
    Report("requested", request);
    if (!Has(request, "held")) return RV_CONTINUE;
    {
      std::lock_guard lock(mutex_);
      held_ = callback;
    }
    Report("held", request);
    return RV_CONTINUE_ASYNC;
  }
  CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                   CefRefPtr<CefRequest> request) override {
    if (!Has(request, "own")) return nullptr;
    static char body[] = "<!doctype html><title>own</title>from the app";
    CefResponse::HeaderMap headers;
    if (Has(request, "cookies")) headers.emplace("Set-Cookie", "from=app");
    return new CefStreamResourceHandler(
        200, "OK", "text/html", headers,
        CefStreamReader::CreateForData(body, sizeof(body) - 1));
  }
  CefRefPtr<CefResponseFilter> GetResourceResponseFilter(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest> request,
      CefRefPtr<CefResponse>) override {
    if (!Has(request, "filtered")) return nullptr;
    Report("response-filter", request);
    return new CopyFilter;
  }
  void OnResourceLoadComplete(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                              CefRefPtr<CefRequest> request, CefRefPtr<CefResponse>,
                              URLRequestStatus status, int64_t received) override {
    auto fields = Event("request-complete", name_);
    fields->SetString("url", request->GetURL());
    fields->SetString("request", std::to_string(request->GetIdentifier()));
    fields->SetInt("status", status);
    fields->SetInt("received", static_cast<int>(received));
    Emit(fields);
  }
  void OnProtocolExecution(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                           CefRefPtr<CefRequest> request, bool& allow) override {
    allow = false;
    Report("protocol", request);
  }

  bool Continue() {
    CefRefPtr<CefCallback> held;
    {
      std::lock_guard lock(mutex_);
      held.swap(held_);
    }
    if (held) held->Continue();
    return !!held;
  }

 private:
  static bool Has(CefRefPtr<CefRequest> request, const char* word) {
    return request->GetURL().ToString().find(word) != std::string::npos;
  }
  void Report(const char* event, CefRefPtr<CefRequest> request) {
    auto fields = Event(event, name_);
    fields->SetString("url", request->GetURL());
    fields->SetString("request", std::to_string(request->GetIdentifier()));
    Emit(fields);
  }

  const std::string name_;
  std::mutex mutex_;
  CefRefPtr<CefCallback> held_;
  IMPLEMENT_REFCOUNTING(Requests);
};

class View;
struct Context {
  CefRefPtr<CefRequestContext> request;
  CefRefPtr<AlloyProfile> profile;
};
std::map<std::string, Context> contexts;
std::map<std::string, CefRefPtr<View>> views;
bool quitting = false;

// A question about a download that the app answers later, also after its view is gone.
struct Unanswered {
  CefRefPtr<CefBeforeDownloadCallback> callback;
  std::string path;
};
std::map<int, Unanswered> unanswered;

void QuitWhenClosed();

class View final : public CefClient,
                   public CefContextMenuHandler,
                   public CefDialogHandler,
                   public CefDisplayHandler,
                   public CefDownloadHandler,
                   public CefLifeSpanHandler,
                   public CefLoadHandler,
                   public CefPermissionHandler,
                   public CefRenderHandler {
 public:
  View(std::string name, std::string folder, CefRefPtr<Requests> requests = nullptr)
      : requests(std::move(requests)), name_(std::move(name)), folder_(std::move(folder)) {}

  CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }
  CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override {
    return questions == "none" ? nullptr : this;
  }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return requests; }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 800, 600);
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&,
               const void*, int, int) override {}

  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int,
                     const CefString&, const CefString&,
                     cef_window_open_disposition_t, bool, const CefPopupFeatures&,
                     CefWindowInfo& info, CefRefPtr<CefClient>& client,
                     CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&,
                     bool*) override {
    info.SetAsWindowless(kNullWindowHandle);
    CefRefPtr<View> popup = new View(name_ + "-popup", folder_);
    views[popup->name_] = popup;
    client = popup;
    return false;
  }
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    browser_ = browser;
    browser->GetHost()->SetFocus(true);
    Emit(Event("created", name_));
  }
  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    browser_ = nullptr;
    Emit(Event("closed", name_));
    CefPostTask(TID_UI, new Task([name = name_] {
      views.erase(name);
      QuitWhenClosed();
    }));
  }
  void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                 int status) override {
    if (!frame->IsMain()) return;
    auto fields = Event("loaded", name_);
    fields->SetString("url", frame->GetURL());
    fields->SetInt("status", status);
    Emit(fields);
  }
  void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, ErrorCode error,
                   const CefString&, const CefString& url) override {
    if (!frame->IsMain()) return;
    auto fields = Event("load-error", name_);
    fields->SetString("url", url);
    fields->SetInt("error", error);
    Emit(fields);
  }
  void OnLoadingStateChange(CefRefPtr<CefBrowser>, bool loading, bool, bool) override {
    auto fields = Event("loading", name_);
    fields->SetBool("loading", loading);
    Emit(fields);
  }
  bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t,
                        const CefString& message, const CefString&, int) override {
    auto fields = Event("console", name_);
    fields->SetString("text", message);
    Emit(fields);
    return true;
  }

  // Reports the default items of the menu and shows none.
  void OnBeforeContextMenu(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                           CefRefPtr<CefContextMenuParams>,
                           CefRefPtr<CefMenuModel> model) override {
    auto items = CefListValue::Create();
    for (size_t index = 0; index < model->GetCount(); ++index) {
      items->SetInt(index, model->GetCommandIdAt(index));
    }
    auto fields = Event("menu", name_);
    fields->SetList("items", items);
    Emit(fields);
  }
  bool RunContextMenu(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                      CefRefPtr<CefContextMenuParams>, CefRefPtr<CefMenuModel>,
                      CefRefPtr<CefRunContextMenuCallback> callback) override {
    callback->Cancel();
    return true;
  }

  // Chooses |upload|, or lets go of the question if there is none.
  bool OnFileDialog(CefRefPtr<CefBrowser>, FileDialogMode mode, const CefString&,
                    const CefString&, const std::vector<CefString>&,
                    const std::vector<CefString>&, const std::vector<CefString>&,
                    CefRefPtr<CefFileDialogCallback> callback) override {
    auto fields = Event("file-dialog", name_);
    fields->SetBool("folder", mode == FILE_DIALOG_OPEN_FOLDER);
    Emit(fields);
    if (upload.empty()) {
      callback->Cancel();
    } else {
      callback->Continue({upload});
    }
    return true;
  }

  bool CanDownload(CefRefPtr<CefBrowser>, const CefString& url,
                   const CefString&) override {
    auto fields = Event("can-download", name_);
    fields->SetString("url", url.ToString().substr(0, 200));
    Emit(fields);
    return allowed;
  }
  bool OnBeforeDownload(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                        const CefString& suggested,
                        CefRefPtr<CefBeforeDownloadCallback> callback) override {
    auto fields = Event("before-download", name_);
    fields->SetInt("id", static_cast<int>(item->GetId()));
    fields->SetString("suggested", suggested);
    fields->SetInt("total", static_cast<int>(item->GetTotalBytes()));
    Emit(fields);
    if (answer == "refuse") return false;
    if (answer == "later") {
      unanswered[static_cast<int>(item->GetId())] = {callback, folder_ + "/" + suggested.ToString()};
    }
    if (answer == "save") callback->Continue(folder_ + "/" + suggested.ToString(), false);
    return true;  // Any other answer drops the callback, which cancels.
  }

  // "decline" leaves the question to the engine.
  bool OnShowPermissionPrompt(CefRefPtr<CefBrowser>, uint64_t, const CefString&,
                              uint32_t permissions,
                              CefRefPtr<CefPermissionPromptCallback> callback) override {
    auto fields = Event("question", name_);
    fields->SetInt("permissions", static_cast<int>(permissions));
    Emit(fields);
    if (questions == "decline") return false;
    callback->Continue(questions == "accept" ? CEF_PERMISSION_RESULT_ACCEPT
                                             : CEF_PERMISSION_RESULT_DENY);
    return true;
  }
  void OnDownloadUpdated(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                         CefRefPtr<CefDownloadItemCallback> callback) override {
    controls[static_cast<int>(item->GetId())] = callback;
    auto fields = Event("update", name_);
    fields->SetInt("id", static_cast<int>(item->GetId()));
    fields->SetString("state", StateOf(item));
    fields->SetBool("paused", item->IsPaused());
    fields->SetInt("received", static_cast<int>(item->GetReceivedBytes()));
    fields->SetInt("reason", item->GetInterruptReason());
    fields->SetString("path", item->GetFullPath());
    Emit(fields);
  }

  void Point() {
    // Always somewhere else than before, or the page would not hear of it.
    CefMouseEvent mouse;
    mouse.x = 24 + (++moves_ % 8);
    mouse.y = 24;
    browser_->GetHost()->SendMouseMoveEvent(mouse, false);
  }
  void Click(cef_mouse_button_type_t button = MBT_LEFT) {
    CefMouseEvent mouse;
    mouse.x = 24;
    mouse.y = 24;
    browser_->GetHost()->SendMouseClickEvent(mouse, button, false, 1);
    browser_->GetHost()->SendMouseClickEvent(mouse, button, true, 1);
  }
  CefRefPtr<CefBrowser> browser() const { return browser_; }

  const CefRefPtr<Requests> requests;
  bool allowed = true;
  std::string answer = "save";
  std::string questions = "none";
  std::string upload;
  std::map<int, CefRefPtr<CefDownloadItemCallback>> controls;

 private:
  const std::string name_;
  const std::string folder_;
  CefRefPtr<CefBrowser> browser_;
  int moves_ = 0;
  IMPLEMENT_REFCOUNTING(View);
};

// An app with a loop of its own gives Alloy its turns, as a toolkit's app does.
class OwnLoop {
 public:
  // Any thread.
  void Schedule(int64_t delay_ms) {
    std::lock_guard lock(mutex_);
    due_ = Clock::now() + std::chrono::milliseconds(std::max<int64_t>(delay_ms, 0));
    changed_.notify_one();
  }
  void Quit() { quit_ = true; }
  void Run() {
    while (!quit_) {
      {
        std::unique_lock lock(mutex_);
        const auto latest = Clock::now() + std::chrono::milliseconds(30);
        while (Clock::now() < std::min(due_, latest)) changed_.wait_until(lock, std::min(due_, latest));
        due_ = Clock::time_point::max();
      }
      CefDoMessageLoopWork();
    }
  }

 private:
  using Clock = std::chrono::steady_clock;
  std::mutex mutex_;
  std::condition_variable changed_;
  Clock::time_point due_ = Clock::time_point::max();
  bool quit_ = false;  // Main thread.
};
OwnLoop* own_loop = nullptr;

void QuitWhenClosed() {
  if (!quitting || !views.empty()) return;
  unanswered.clear();
  contexts.clear();
  if (own_loop) own_loop->Quit();
  else CefQuitMessageLoop();
}

class Initialized final : public CefRequestContextHandler {
 public:
  explicit Initialized(std::string name) : name_(std::move(name)) {}
  void OnRequestContextInitialized(CefRefPtr<CefRequestContext>) override {
    EmitResult("context", name_, true);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Initialized);
};

class Encrypted final : public AlloyRequestContextCallback {
 public:
  explicit Encrypted(std::string name) : name_(std::move(name)) {}
  void OnComplete(alloy_site_settings_result_t result,
                  CefRefPtr<CefRequestContext> context) override {
    contexts[name_].request = context;
    EmitResult("context", name_, result == ALLOY_SETTINGS_OK && context);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Encrypted);
};

class Locked final : public AlloyProfileLockCallback {
 public:
  explicit Locked(std::string name) : name_(std::move(name)) {}
  void OnComplete(alloy_site_settings_result_t result) override {
    EmitResult("locked", name_, result == ALLOY_SETTINGS_OK);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Locked);
};

class Readiness final : public AlloyDataReadinessObserver {
 public:
  explicit Readiness(std::string name) : name_(std::move(name)) {}
  void OnDataReadinessChanged(CefRefPtr<AlloyDataReadiness>) override {
    Emit(Event("readiness", name_));
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Readiness);
};

class Deleted final : public AlloyRecordDeletionCallback {
 public:
  explicit Deleted(std::string name) : name_(std::move(name)) {}
  void OnComplete(alloy_site_settings_result_t result, bool pending) override {
    EmitResult("deleted", name_, result == ALLOY_SETTINGS_OK && !pending);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Deleted);
};

class Records final : public AlloySiteRecordsCallback {
 public:
  explicit Records(std::string name) : name_(std::move(name)) {}
  void OnComplete(alloy_site_settings_result_t result,
                  const std::vector<CefRefPtr<AlloySiteRecord>>& records) override {
    auto domains = CefListValue::Create();
    for (const auto& record : records) {
      domains->SetString(domains->GetSize(), record->GetDomain());
    }
    auto fields = Event("records", name_);
    fields->SetBool("ok", result == ALLOY_SETTINGS_OK);
    fields->SetBool("cancelled", result == ALLOY_SETTINGS_CANCELLED);
    fields->SetList("domains", domains);
    Emit(fields);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Records);
};

class Details final : public AlloySiteRecordDetailsCallback {
 public:
  explicit Details(std::string name) : name_(std::move(name)) {}
  void OnComplete(alloy_site_settings_result_t result, CefRefPtr<AlloySiteRecordDetails> details) override {
    auto fields = Event("details", name_);
    fields->SetInt("result", result);
    if (details) {
      fields->SetString("domain", details->GetDomain());
      fields->SetInt("size", static_cast<int>(details->GetStoredSize()));
      fields->SetInt("stored", details->GetStoredCookieCount());
      fields->SetInt("session", details->GetSessionCookieCount());
    }
    Emit(fields);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Details);
};

void CreateContext(const std::string& name, const std::string& mode,
                   const std::string& path) {
  Context& context = contexts[name];
  if (mode == "stateless") {
    context.request = AlloyCreateStatelessRequestContext(ALLOY_NETWORK_STATE_CUT,
                                                         new Initialized(name));
  } else if (mode == "memory") {
    context.request = AlloyCreateMemoryRequestContext(new Initialized(name));
  } else if (mode == "encrypted") {
    context.profile = AlloyCreateProfile(path, kPassword);
    if (!context.profile) {
      context.profile = AlloyOpenProfile(path);
      if (!context.profile || !context.profile->UnlockWithPassword(kPassword)) {
        EmitResult("context", name, false);
        return;
      }
    }
    AlloyCreateEncryptedRequestContext(context.profile, nullptr, new Encrypted(name));
  } else {
    context.request = CefRequestContext::GetGlobalContext();
    EmitResult("context", name, !!context.request);
  }
}

void CreateView(const std::string& name, const Context& context,
                const std::string& url, const std::string& folder, bool requests) {
  CefRefPtr<View> view =
      new View(name, folder, requests ? CefRefPtr<Requests>(new Requests(name)) : nullptr);
  views[name] = view;
  CefWindowInfo info;
  info.SetAsWindowless(kNullWindowHandle);
  info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
  if (!CefBrowserHost::CreateBrowser(info, view, url, CefBrowserSettings{}, nullptr,
                                     context.request)) {
    EmitResult("create-failed", name, false);
  }
}

// The clipboard of a desktop, kept by the app. Content travels as base64.
class Desktop final : public AlloyClipboardHandler {
 public:
  std::map<std::string, std::string> has;
  void OnCopy(bool selection, CefRefPtr<AlloyClipboardContent> content) override {
    if (selection) return;  // Selecting text would change it all the time.
    has.clear();
    auto copied = CefDictionaryValue::Create();
    std::vector<CefString> formats;
    content->GetFormats(formats);
    for (const auto& format : formats) {
      std::string bytes;
      if (auto data = content->GetData(format)) {
        bytes.resize(data->GetSize());
        data->GetData(bytes.data(), bytes.size(), 0);
      }
      has[format.ToString()] = bytes;
      copied->SetString(format, CefBase64Encode(bytes.data(), bytes.size()));
    }
    auto fields = Event("copied", "app");
    fields->SetDictionary("content", copied);
    Emit(fields);
  }
  void GetFormats(bool selection, std::vector<CefString>& formats) override {
    if (selection) return;
    for (const auto& [format, _] : has) formats.push_back(format);
  }
  void OnRead(bool selection, const CefString& format,
              CefRefPtr<AlloyClipboardReadCallback> callback) override {
    auto found = has.find(format.ToString());
    if (selection || found == has.end()) return;  // Letting go answers, too.
    // A toolkit answers later and somewhere else.
    std::thread([bytes = found->second, callback] {
      callback->Complete(CefBinaryValue::Create(bytes.data(), bytes.size()));
      callback->Complete(nullptr);  // Only the first call counts.
    }).detach();
  }

 private:
  IMPLEMENT_REFCOUNTING(Desktop);
};
CefRefPtr<Desktop> desktop;

void Perform(const std::string& line) {
  auto parsed = CefParseJSON(line, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) {
    EmitResult("bad-command", line, false);
    return;
  }
  auto command = parsed->GetDictionary();
  auto text = [&](const char* key) { return command->GetString(key).ToString(); };
  const std::string verb = text("do");
  const std::string name = text("name");
  if (verb == "context") {
    CreateContext(name, text("mode"), text("path"));
  } else if (verb == "release") {
    contexts.erase(name);
    EmitResult("released", name, true);
  } else if (verb == "allow") {
    for (auto type : {CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS,
                      CEF_CONTENT_SETTING_TYPE_BACKGROUND_SYNC}) {
      contexts[name].request->SetContentSetting(text("url"), "", type,
                                                CEF_CONTENT_SETTING_VALUE_ALLOW);
    }
    EmitResult("allowed", name, true);
  } else if (verb == "lock") {
    contexts[name].profile->LockAsync(new Locked(name));
  } else if (verb == "observe") {
    EmitResult("observe", name, AlloyObserveDataReadiness(contexts[name].request, new Readiness(name)));
  } else if (verb == "stop-observing") {
    EmitResult("stop-observing", name, AlloyObserveDataReadiness(contexts[name].request, nullptr));
  } else if (verb == "adblock-mode") {
    EmitResult("adblock-mode", name, AlloySetAdblockMode(
        contexts[name].request, static_cast<alloy_adblock_mode_t>(command->GetInt("mode"))));
  } else if (verb == "own-rules") {
    EmitResult("own-rules", name, AlloySetAdBlockCustomFilters(contexts[name].request, text("rules")));
  } else if (verb == "global-preference") {
    CefString error;
    EmitResult("global-preference", name, CefPreferenceManager::GetGlobalPreferenceManager()->SetPreference(
        text("preference"), command->GetValue("value"), error));
  } else if (verb == "protection") {
    auto protection = AlloyGetEffectiveProtection(contexts[name].request, text("url"), nullptr, nullptr);
    auto fields = Event("protection", name);
    fields->SetInt("adblock", protection ? protection->GetAdblockMode() : -1);
    Emit(fields);
  } else if (verb == "delete") {
    contexts[name].profile->DeleteSiteRecord(text("url"), new Deleted(name));
  } else if (verb == "records") {
    contexts[name].profile->ListSiteRecords(new Records(name));
  } else if (verb == "details") {
    contexts[name].profile->GetSiteRecordDetails(text("url"), new Details(name));
  } else if (verb == "second-context") {
    // Another context of the profile of |name|.
    contexts[text("second")].profile = contexts[name].profile;
    AlloyCreateEncryptedRequestContext(contexts[name].profile, nullptr, new Encrypted(text("second")));
  } else if (verb == "decay") {
    EmitResult("decay", name, contexts[name].profile->SetDecaySettings(
        command->GetInt("seconds"), ALLOY_DECAY_SINCE_LAST_VISIT));
  } else if (verb == "view") {
    CreateView(name, contexts[text("context")], text("url"), text("folder"),
               command->GetBool("requests"));
  } else if (verb == "clipboard") {
    desktop = command->GetBool("connected") ? new Desktop : nullptr;
    EmitResult("clipboard", name, AlloySetClipboardHandler(desktop));
  } else if (verb == "desktop-copy") {
    auto content = command->GetDictionary("content");
    CefDictionaryValue::KeyList formats;
    content->GetKeys(formats);
    if (desktop) desktop->has.clear();
    for (const auto& format : formats) {
      auto data = CefBase64Decode(content->GetString(format));
      std::string bytes(data->GetSize(), 0);
      data->GetData(bytes.data(), bytes.size(), 0);
      if (desktop) desktop->has[format.ToString()] = bytes;
    }
    EmitResult("desktop-copy", name, AlloyClipboardChanged(false));
  } else if (verb == "settle") {
    // The answer comes after every task that the UI and the IO thread had open for each other.
    CefPostTask(TID_IO, new Task([name] {
      CefPostTask(TID_UI, new Task([name] { EmitResult("settled", name, true); }));
    }));
  } else if (verb == "answer") {
    auto question = unanswered.extract(command->GetInt("id"));
    if (question && command->GetBool("save")) {
      question.mapped().callback->Continue(question.mapped().path, false);
    }
    EmitResult("answered", name, !question.empty());
  } else if (verb == "quit") {
    quitting = true;
    std::vector<CefRefPtr<CefBrowser>> open;
    for (const auto& [key, view] : views) {
      if (view->browser()) open.push_back(view->browser());
    }
    for (const auto& browser : open) browser->GetHost()->CloseBrowser(true);
    QuitWhenClosed();
  } else if (auto found = views.find(name); found == views.end() || !found->second->browser()) {
    EmitResult("no-view", name, false);
  } else if (CefRefPtr<View> view = found->second; verb == "load") {
    view->browser()->GetMainFrame()->LoadURL(text("url"));
  } else if (verb == "continue") {
    EmitResult("continued", name, view->requests && view->requests->Continue());
  } else if (verb == "script") {
    view->browser()->GetMainFrame()->ExecuteJavaScript(text("code"), "", 0);
  } else if (verb == "click") {
    view->Click();
  } else if (verb == "ctrl") {
    CefKeyEvent key;
    key.windows_key_code = text("key")[0];
    key.modifiers = EVENTFLAG_CONTROL_DOWN;
    for (auto type : {KEYEVENT_RAWKEYDOWN, KEYEVENT_KEYUP}) {
      key.type = type;
      view->browser()->GetHost()->SendKeyEvent(key);
    }
  } else if (verb == "menu") {
    view->Click(MBT_RIGHT);
  } else if (verb == "view-source") {
    // The answer to the second call follows whatever the first one did.
    view->browser()->GetMainFrame()->ViewSource();
    view->browser()->GetMainFrame()->GetSource(new Source(name));
  } else if (verb == "hide") {
    view->browser()->GetHost()->WasHidden(true);
    EmitResult("hidden", name, true);
  } else if (verb == "point") {
    view->Point();
  } else if (verb == "app-download") {
    EmitResult("app-download", name, AlloyStartAppDownload(
        view->browser()->GetHost(), ALLOY_APP_REQUEST_PURPOSE_APP_DOWNLOAD,
        text("url"), ""));
  } else if (verb == "devtools") {
    EmitResult("devtools", name, view->browser()->GetHost()->ExecuteDevToolsMethod(
        0, text("method"), command->GetDictionary("params")) != 0);
  } else if (verb == "policy") {
    view->allowed = command->GetBool("allowed");
    view->answer = text("answer");
    if (command->HasKey("questions")) view->questions = text("questions");
    EmitResult("policy", name, true);
  } else if (verb == "upload") {
    view->upload = text("path");
    EmitResult("upload", name, true);
  } else if (verb == "close") {
    view->browser()->GetHost()->CloseBrowser(true);
  } else if (auto control = view->controls[command->GetInt("id")]; !control) {
    EmitResult("no-download", name, false);
  } else if (verb == "cancel") {
    control->Cancel();
  } else if (verb == "pause") {
    control->Pause();
  } else if (verb == "resume") {
    control->Resume();
  }
}

class App final : public CefApp, public CefBrowserProcessHandler {
 public:
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  void OnContextInitialized() override {
    EmitResult("ready", "app", true);
    // Before any job runs that the start has left for later.
    if (std::getenv("PROBE_QUIT_AT_ONCE")) {
      quitting = true;
      QuitWhenClosed();
    }
  }
  void OnScheduleMessagePumpWork(int64_t delay_ms) override {
    if (own_loop) own_loop->Schedule(delay_ms);
  }

 private:
  IMPLEMENT_REFCOUNTING(App);
};

}  // namespace

int main(int argc, char** argv) {
  // Chromium may overwrite argv while setting the process title.
  const std::string root = argc > 1 ? argv[1] : "";
  CefMainArgs args(argc, argv);
  CefRefPtr<App> app = new App;
  if (int result = CefExecuteProcess(args, app, nullptr); result >= 0) return result;
  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  if (root != "no-folder") CefString(&settings.root_cache_path) = root;
  if (const char* disk = std::getenv("PROBE_PROFILE_ON_DISK")) CefString(&settings.cache_path) = disk;
  OwnLoop loop;
  if (std::getenv("PROBE_OWN_LOOP")) {
    own_loop = &loop;
    settings.external_message_pump = true;
  }
  if (!CefInitialize(args, settings, app, nullptr)) return 1;
  std::thread([] {
    for (std::string line; std::getline(std::cin, line);) {
      CefPostTask(TID_UI, new Task([line] { Perform(line); }));
    }
  }).detach();
  if (own_loop) {
    loop.Run();
    CefDoMessageLoopWork();  // Alloy sees that the last contexts are gone.
  } else if (!quitting) {  // The loop would not hear of a quit from before it.
    CefRunMessageLoop();
  }
  CefShutdown();
  std::puts("{\"event\":\"shutdown\",\"name\":\"app\"}");
  return 0;
}
