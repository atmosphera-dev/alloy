// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// An app with regular off-screen views, driven by regular_download_probe.py:
// one JSON command per input line, one JSON event per output line.
#include <cstdio>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "include/alloy/alloy_app_network.h"
#include "include/alloy/alloy_profile.h"
#include "include/alloy/alloy_request_context.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_context_menu_handler.h"
#include "include/cef_download_handler.h"
#include "include/cef_parser.h"
#include "include/cef_string_visitor.h"
#include "include/cef_task.h"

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

class View;
struct Context {
  CefRefPtr<CefRequestContext> request;
  CefRefPtr<AlloyProfile> profile;
};
std::map<std::string, Context> contexts;
std::map<std::string, CefRefPtr<View>> views;
bool quitting = false;

void QuitWhenClosed();

class View final : public CefClient,
                   public CefContextMenuHandler,
                   public CefDisplayHandler,
                   public CefDownloadHandler,
                   public CefLifeSpanHandler,
                   public CefLoadHandler,
                   public CefRenderHandler {
 public:
  View(std::string name, std::string folder)
      : name_(std::move(name)), folder_(std::move(folder)) {}

  CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }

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
    Emit(fields);
    if (answer == "refuse") return false;
    if (answer == "save") callback->Continue(folder_ + "/" + suggested.ToString(), false);
    return true;  // Any other answer drops the callback, which cancels.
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

  bool allowed = true;
  std::string answer = "save";
  std::map<int, CefRefPtr<CefDownloadItemCallback>> controls;

 private:
  const std::string name_;
  const std::string folder_;
  CefRefPtr<CefBrowser> browser_;
  int moves_ = 0;
  IMPLEMENT_REFCOUNTING(View);
};

void QuitWhenClosed() {
  if (!quitting || !views.empty()) return;
  contexts.clear();
  CefQuitMessageLoop();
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
                const std::string& url, const std::string& folder) {
  CefRefPtr<View> view = new View(name, folder);
  views[name] = view;
  CefWindowInfo info;
  info.SetAsWindowless(kNullWindowHandle);
  info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
  if (!CefBrowserHost::CreateBrowser(info, view, url, CefBrowserSettings{}, nullptr,
                                     context.request)) {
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
  } else if (verb == "delete") {
    contexts[name].profile->DeleteSiteRecord(text("url"), new Deleted(name));
  } else if (verb == "records") {
    contexts[name].profile->ListSiteRecords(new Records(name));
  } else if (verb == "decay") {
    EmitResult("decay", name, contexts[name].profile->SetDecaySettings(
        command->GetInt("seconds"), ALLOY_DECAY_SINCE_LAST_VISIT));
  } else if (verb == "view") {
    CreateView(name, contexts[text("context")], text("url"), text("folder"));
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
  } else if (verb == "script") {
    view->browser()->GetMainFrame()->ExecuteJavaScript(text("code"), "", 0);
  } else if (verb == "click") {
    view->Click();
  } else if (verb == "menu") {
    view->Click(MBT_RIGHT);
  } else if (verb == "view-source") {
    // The answer to the second call follows whatever the first one did.
    view->browser()->GetMainFrame()->ViewSource();
    view->browser()->GetMainFrame()->GetSource(new Source(name));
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
    EmitResult("policy", name, true);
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
  void OnContextInitialized() override { EmitResult("ready", "app", true); }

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
