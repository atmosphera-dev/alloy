// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// An app with regular off-screen views that inspects its own pages, driven by
// regular_devtools_probe.py, regular_page_probe.py and regular_answers_probe.py: one JSON command per input
// line, one JSON event per output line. DevTools goes in through SendDevToolsMessage, or for one case
// ExecuteDevToolsMethod, and comes back only through OnDevToolsMessage.
#include <cstdio>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "include/alloy/alloy_app_network.h"
#include "include/alloy/alloy_guard.h"
#include "include/alloy/alloy_profile.h"
#include "include/alloy/alloy_request_context.h"
#include "include/alloy/alloy_view.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_devtools_message_observer.h"
#include "include/cef_download_handler.h"
#include "include/cef_find_handler.h"
#include "include/cef_origin_whitelist.h"
#include "include/cef_parser.h"
#include "include/cef_registration.h"
#include "include/cef_request_handler.h"
#include "include/cef_resource_handler.h"
#include "include/cef_scheme.h"
#include "include/cef_task.h"

namespace {

constexpr char kPassword[] = "regular-devtools-probe";
// The app refuses every request whose address contains this.
constexpr char kRefused[] = "refused-by-the-app";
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

class Inspector final : public CefDevToolsMessageObserver {
 public:
  explicit Inspector(std::string name) : name_(std::move(name)) {}
  bool OnDevToolsMessage(CefRefPtr<CefBrowser>, const void* message,
                         size_t size) override {
    auto fields = Event("cdp", name_);
    fields->SetString("message", std::string(static_cast<const char*>(message), size));
    Emit(fields);
    return true;
  }
  void OnDevToolsAgentAttached(CefRefPtr<CefBrowser>) override {
    Emit(Event("attached", name_));
  }
  void OnDevToolsAgentDetached(CefRefPtr<CefBrowser>) override {
    Emit(Event("detached", name_));
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Inspector);
};

class View;
struct Context {
  CefRefPtr<CefRequestContext> request;
  CefRefPtr<AlloyProfile> profile;
};
std::map<std::string, Context> contexts;
std::map<std::string, CefRefPtr<AlloyAppRequest>> requests;
std::map<std::string, CefRefPtr<View>> views;
// Kept past the views, so that a message after the end would still be seen.
std::vector<CefRefPtr<CefRegistration>> registrations;
bool quitting = false;
std::string downloads;  // Where files go that pages turn into.

void QuitWhenClosed() {
  if (!quitting || !views.empty()) return;
  registrations.clear();
  requests.clear();
  contexts.clear();
  CefQuitMessageLoop();
}

class View final : public CefClient,
                   public CefDownloadHandler,
                   public CefFindHandler,
                   public CefLifeSpanHandler,
                   public CefLoadHandler,
                   public CefRenderHandler,
                   public CefRequestHandler,
                   public CefResourceRequestHandler {
 public:
  // |zoom| is what the view gets before its first page: its own size from then on.
  explicit View(std::string name, Fields zoom = nullptr)
      // A copy, because the command is gone before the browser is there.
      : name_(std::move(name)), zoom_(zoom ? zoom->Copy(false) : nullptr) {}

  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  CefRefPtr<CefFindHandler> GetFindHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
  CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest>, bool,
      bool, const CefString&, bool&) override {
    return this;
  }
  ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                   CefRefPtr<CefRequest> request,
                                   CefRefPtr<CefCallback>) override {
    return request->GetURL().ToString().find(kRefused) == std::string::npos
               ? RV_CONTINUE
               : RV_CANCEL;
  }

  bool OnBeforeDownload(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem>,
                        const CefString& name,
                        CefRefPtr<CefBeforeDownloadCallback> callback) override {
    callback->Continue(downloads + "/" + name.ToString(), false);
    return true;
  }
  void OnDownloadUpdated(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                         CefRefPtr<CefDownloadItemCallback>) override {
    if (item->IsInProgress()) return;
    EmitResult("downloaded", name_, item->IsComplete());
  }

  void OnFindResult(CefRefPtr<CefBrowser>, int, int count, const CefRect&,
                    int active, bool last) override {
    auto fields = Event("found", name_);
    fields->SetInt("count", count);
    fields->SetInt("active", active);
    fields->SetBool("last", last);
    Emit(fields);
  }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 800, 600);
  }
  // What is drawn in the corner: the colour and how far it goes to the right. A page
  // with a mark there shows its size in every picture, also in the first one.
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList&,
               const void* buffer, int width, int height) override {
    if (type != PET_VIEW || width < 1 || height < 4) return;
    const auto* row = static_cast<const uint32_t*>(buffer) + 3 * width;
    int end = 1;
    while (end < width && row[end] == row[0]) ++end;
    const std::pair<uint32_t, int> drawn(row[0] & 0xffffff, end);
    if (drawn == drawn_) return;
    drawn_ = drawn;
    auto fields = Event("drawn", name_);
    fields->SetInt("color", static_cast<int>(drawn.first));
    fields->SetInt("width", end);
    Emit(fields);
  }

  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int id,
                     const CefString& url, const CefString&, cef_window_open_disposition_t,
                     bool, const CefPopupFeatures&, CefWindowInfo& info,
                     CefRefPtr<CefClient>& client, CefBrowserSettings&,
                     CefRefPtr<CefDictionaryValue>&, bool*) override {
    const std::string name = name_ + "-popup-" + std::to_string(id);
    CefRefPtr<View> popup = new View(name);
    views[name] = popup;
    client = popup;
    info.SetAsWindowless(kNullWindowHandle);
    info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
    auto fields = Event("popup", name_);
    fields->SetString("view", name);
    fields->SetString("url", url);
    Emit(fields);
    return false;
  }
  void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus, int,
                                 const CefString&) override {
    Emit(Event("crashed", name_));
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    browser_ = browser;
    if (zoom_) {
      EmitResult("zoom-per-view", name_, AlloySetZoomPerView(browser->GetHost(), true));
      browser->GetHost()->SetZoomLevel(zoom_->GetDouble("level"));
    }
    registrations.push_back(
        browser->GetHost()->AddDevToolsMessageObserver(new Inspector(name_)));
  }
  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    browser_ = nullptr;
    Emit(Event("closed", name_));
    CefPostTask(TID_UI, new Task([name = name_] {
      views.erase(name);
      QuitWhenClosed();
    }));
  }
  void OnLoadStart(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, TransitionType) override {
    if (frame->IsMain()) drawn_ = {};  // So that each page tells of its first picture.
  }
  void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                 int status) override {
    if (!frame->IsMain()) return;
    auto fields = Event("loaded", name_);
    fields->SetString("url", frame->GetURL());
    fields->SetInt("status", status);
    Emit(fields);
  }

  void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, ErrorCode code,
                   const CefString&, const CefString& url) override {
    auto fields = Event("load-error", name_);
    fields->SetString("url", url);
    fields->SetInt("code", code);
    fields->SetBool("main", frame->IsMain());
    Emit(fields);
  }

  CefRefPtr<CefBrowser> browser() const { return browser_; }

 private:
  const std::string name_;
  const Fields zoom_;
  std::pair<uint32_t, int> drawn_;
  CefRefPtr<CefBrowser> browser_;
  IMPLEMENT_REFCOUNTING(View);
};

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

class Deleted final : public AlloyRecordDeletionCallback {
 public:
  explicit Deleted(std::string name) : name_(std::move(name)) {}
  void OnComplete(alloy_site_settings_result_t result, bool) override {
    auto fields = Event("deleted", name_);
    fields->SetBool("ok", result == ALLOY_SETTINGS_OK);
    fields->SetInt("result", result);
    Emit(fields);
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
    auto visits = CefDictionaryValue::Create();
    for (const auto& record : records) {
      visits->SetString(record->GetDomain(), std::to_string(record->GetLastVisit()));
    }
    auto fields = Event("records", name_);
    fields->SetBool("ok", result == ALLOY_SETTINGS_OK);
    fields->SetDictionary("visits", visits);
    Emit(fields);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Records);
};

class Details final : public AlloySiteRecordDetailsCallback {
 public:
  explicit Details(std::string name) : name_(std::move(name)) {}
  void OnComplete(alloy_site_settings_result_t result,
                  CefRefPtr<AlloySiteRecordDetails> details) override {
    auto fields = Event("details", name_);
    fields->SetBool("ok", result == ALLOY_SETTINGS_OK);
    fields->SetBool("record", !!details);
    if (details) {
      fields->SetInt("stored_cookies", details->GetStoredCookieCount());
      fields->SetInt("session_cookies", details->GetSessionCookieCount());
    }
    Emit(fields);
  }

 private:
  const std::string name_;
  IMPLEMENT_REFCOUNTING(Details);
};

// Pages of the app itself, on schemes of its own. All but the plain one have hosts, and so an
// origin and a record.
constexpr char kOwnScheme[] = "probe-app";
constexpr char kPlainScheme[] = "probe-plain";
constexpr char kPageScheme[] = "page";
// What the app says at an address, if it was told. Otherwise the same short page everywhere.
struct Answer {
  std::string type = "text/html", body = "<!doctype html><title>own</title><p>own</p>";
  CefResponse::HeaderMap headers;
  int status = 200;
};
std::map<std::string, Answer> answers;

class OwnPage final : public CefResourceHandler {
 public:
  explicit OwnPage(Answer answer) : answer_(std::move(answer)), body_(answer_.body) {}
  bool Open(CefRefPtr<CefRequest>, bool& handled, CefRefPtr<CefCallback>) override {
    return handled = true;
  }
  void GetResponseHeaders(CefRefPtr<CefResponse> response, int64_t& length, CefString&) override {
    response->SetHeaderMap(answer_.headers);
    response->SetMimeType(answer_.type);
    response->SetStatus(answer_.status);
    length = body_.size();
  }
  bool Read(void* out, int room, int& read, CefRefPtr<CefResourceReadCallback>) override {
    read = static_cast<int>(body_.copy(static_cast<char*>(out), room, sent_));
    sent_ += read;
    return read > 0;
  }
  void Cancel() override {}

 private:
  const Answer answer_;
  const std::string& body_;
  size_t sent_ = 0;
  IMPLEMENT_REFCOUNTING(OwnPage);
};
class OwnPages final : public CefSchemeHandlerFactory {
 public:
  CefRefPtr<CefResourceHandler> Create(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, const CefString&,
                                       CefRefPtr<CefRequest> request) override {
    const auto found = answers.find(request->GetURL());
    return new OwnPage(found == answers.end() ? Answer() : found->second);
  }

 private:
  IMPLEMENT_REFCOUNTING(OwnPages);
};

// A request that the app declares for a purpose of its own.
class Asset final : public AlloyAppRequestClient {
 public:
  explicit Asset(std::string name) : name_(std::move(name)) {}
  void OnData(const void*, size_t length) override { size_ += length; }
  void OnComplete(cef_errorcode_t error, CefRefPtr<CefResponse>) override {
    auto fields = Event("asset", name_);
    fields->SetInt("code", error);
    fields->SetInt("size", static_cast<int>(size_));
    Emit(fields);
  }

 private:
  const std::string name_;
  size_t size_ = 0;
  IMPLEMENT_REFCOUNTING(Asset);
};

void Unlock(const std::string& name) {
  Context& context = contexts[name];
  context.request = nullptr;
  if (!context.profile->UnlockWithPassword(kPassword)) {
    EmitResult("context", name, false);
    return;
  }
  AlloyCreateEncryptedRequestContext(context.profile, nullptr, new Encrypted(name));
}

void EmitPreferences(const std::string& name) {
  auto fields = Event("preferences", name);
  fields->SetDictionary("values", contexts[name].request->GetAllPreferences(false));
  Emit(fields);
}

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
      EmitResult("context", name, false);
      return;
    }
    AlloyCreateEncryptedRequestContext(context.profile, nullptr, new Encrypted(name));
  } else {
    // Never the global context: it would be a mode nobody asked for.
    EmitResult("context", name, false);
  }
}

void CreateView(const std::string& name, const Context& context,
                const std::string& url, Fields zoom) {
  CefRefPtr<View> view = new View(name, zoom);
  views[name] = view;
  CefWindowInfo info;
  info.SetAsWindowless(kNullWindowHandle);
  info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
  if (!context.request ||
      !CefBrowserHost::CreateBrowser(info, view, url, CefBrowserSettings{}, nullptr,
                                     context.request)) {
    views.erase(name);
    EmitResult("create-failed", name, false);
  }
}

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
  } else if (verb == "lock") {
    contexts[name].profile->LockAsync(new Locked(name));
  } else if (verb == "delete") {
    contexts[name].profile->DeleteSiteRecord(text("url"), new Deleted(name));
  } else if (verb == "unlock") {
    Unlock(name);
  } else if (verb == "deny") {
    EmitResult("denied", name, AlloySetParentalPolicy(
        contexts[name].request, AlloyCreateParentalPolicy(0, {text("host")})));
  } else if (verb == "records") {
    contexts[name].profile->ListSiteRecords(new Records(name));
  } else if (verb == "details") {
    contexts[name].profile->GetSiteRecordDetails(text("url"), new Details(name));
  } else if (verb == "preferences") {
    EmitPreferences(name);
  } else if (verb == "set-preference") {
    CefString error;
    EmitResult("set-preference", name, contexts[name].request->SetPreference(
        text("path"), command->GetValue("value")->Copy(), error));
  } else if (verb == "delete-all") {
    contexts[name].profile->DeleteAllSiteRecords(new Deleted(name));
  } else if (verb == "own-pages") {
    EmitResult("own-pages", name, contexts[name].request->RegisterSchemeHandlerFactory(
        kOwnScheme, "", new OwnPages) && contexts[name].request->RegisterSchemeHandlerFactory(
        kPlainScheme, "", new OwnPages) && contexts[name].request->RegisterSchemeHandlerFactory(
        kPageScheme, "", new OwnPages));
  } else if (verb == "own-site") {  // The app answers for a host of the web.
    EmitResult("own-site", name, contexts[name].request->RegisterSchemeHandlerFactory(
        "http", text("host"), new OwnPages));
  } else if (verb == "allow") {
    EmitResult("allow", name, CefAddCrossOriginWhitelistEntry(text("origin"), text("scheme"),
                                                             text("host"), false));
  } else if (verb == "own-answer") {
    Answer& answer = answers[text("url")];
    answer.type = text("type");
    answer.body = text("body");
    if (auto bytes = CefBase64Decode(text("bytes"))) {
      answer.body.assign(static_cast<const char*>(bytes->GetRawData()), bytes->GetSize());
    }
    answer.status = command->HasKey("status") ? command->GetInt("status") : 200;
    answer.headers.clear();
    auto headers = command->GetDictionary("headers");
    CefDictionaryValue::KeyList keys;
    headers->GetKeys(keys);
    for (const auto& key : keys) answer.headers.emplace(key, headers->GetString(key));
    EmitResult("own-answer", name, true);
  } else if (verb == "asset") {
    auto request = CefRequest::Create();
    request->SetURL(text("url"));
    requests[name] = AlloyCreateAppRequest(contexts[text("context")].request,
                                           ALLOY_APP_REQUEST_PURPOSE_EMBEDDER_ASSET, request, new Asset(name));
  } else if (verb == "view") {
    CreateView(name, contexts[text("context")], text("url"), command->GetDictionary("zoom"));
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
  } else if (CefRefPtr<CefBrowser> browser = found->second->browser(); verb == "cdp") {
    const std::string message = text("message");
    if (!browser->GetHost()->SendDevToolsMessage(message.data(), message.size())) {
      EmitResult("cdp-refused", name, false);
    }
  } else if (verb == "execute") {
    const int id = command->GetInt("id");
    EmitResult("executed", name, browser->GetHost()->ExecuteDevToolsMethod(
        id, text("method"), command->GetDictionary("params")) == id);
  } else if (verb == "load") {
    browser->GetMainFrame()->LoadURL(text("url"));
  } else if (verb == "reload") {
    browser->Reload();
  } else if (verb == "stop") {
    browser->StopLoad();
  } else if (verb == "script") {
    browser->GetMainFrame()->ExecuteJavaScript(text("code"), "", 0);
  } else if (verb == "find") {
    browser->GetHost()->Find(text("text"), command->GetBool("forward"), false,
                             command->GetBool("next"));
  } else if (verb == "app-download") {
    EmitResult("app-download", name, AlloyStartAppDownload(
        browser->GetHost(), ALLOY_APP_REQUEST_PURPOSE_APP_DOWNLOAD, text("url"), ""));
  } else if (verb == "zoom") {
    browser->GetHost()->SetZoomLevel(command->GetDouble("level"));
  } else if (verb == "zoom-per-view") {
    EmitResult("zoom-per-view", name,
               AlloySetZoomPerView(browser->GetHost(), command->GetBool("on")));
  } else if (verb == "zoom-step") {
    const auto step = static_cast<cef_zoom_command_t>(command->GetInt("step"));
    EmitResult("zoom-step", name, browser->GetHost()->CanZoom(step));
    browser->GetHost()->Zoom(step);
  } else if (verb == "zoom-level") {
    auto fields = Event("zoom-level", name);
    fields->SetDouble("level", browser->GetHost()->GetZoomLevel());
    Emit(fields);
  } else if (verb == "back") {
    browser->GoBack();
  } else if (verb == "forward") {
    browser->GoForward();
  } else if (verb == "close") {
    browser->GetHost()->CloseBrowser(true);
  } else {
    EmitResult("bad-command", verb, false);
  }
}

class App final : public CefApp, public CefBrowserProcessHandler {
 public:
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  void OnRegisterCustomSchemes(CefRawPtr<CefSchemeRegistrar> registrar) override {
    registrar->AddCustomScheme(kOwnScheme, CEF_SCHEME_OPTION_STANDARD | CEF_SCHEME_OPTION_SECURE |
                                               CEF_SCHEME_OPTION_CORS_ENABLED | CEF_SCHEME_OPTION_FETCH_ENABLED);
    registrar->AddCustomScheme(kPlainScheme, CEF_SCHEME_OPTION_NONE);
    registrar->AddCustomScheme(kPageScheme, CEF_SCHEME_OPTION_STANDARD | CEF_SCHEME_OPTION_CORS_ENABLED);
  }
  void OnContextInitialized() override { EmitResult("ready", "app", true); }

 private:
  IMPLEMENT_REFCOUNTING(App);
};

}  // namespace

int main(int argc, char** argv) {
  // Chromium may overwrite argv while setting the process title.
  const std::string root = argc > 1 ? argv[1] : "";
  downloads = root + "-downloads";
  CefMainArgs args(argc, argv);
  CefRefPtr<App> app = new App;
  if (int result = CefExecuteProcess(args, app, nullptr); result >= 0) return result;
  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  CefString(&settings.root_cache_path) = root;
  if (!CefInitialize(args, settings, app, nullptr)) return 1;
  std::thread([] {
    for (std::string line; std::getline(std::cin, line);) {
      CefPostTask(TID_UI, new Task([line] { Perform(line); }));
    }
  }).detach();
  CefRunMessageLoop();
  CefShutdown();
  std::puts("{\"event\":\"shutdown\",\"name\":\"app\"}");
  return 0;
}
