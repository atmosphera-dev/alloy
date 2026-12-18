// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// M8 Gap 2 (Clarification 9) enumeration and devicechange runtime proof in a
// regular view. Binds EnumerateCapture with AlloyCaptureBindBrowser (except in
// "unbound" mode) and executes stdin commands ("action <name>", "close") so
// the runner's HTTP /action endpoint synchronizes SetDevices/RevokeGrants with
// enumerate_probe.html.
// Usage: alloy_regular_enumerate_probe <url> <mode> <scratch>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "enumerate_fixture.h"
#include "include/cef_api_hash.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_parser.h"
#include "include/cef_task.h"

namespace {

enum class StdinCommandKind { kIgnore, kAction, kClose };

struct StdinCommand {
  StdinCommandKind kind = StdinCommandKind::kIgnore;
  std::string arg;
};

enum class TeardownStep { kCloseOk, kCloseTimedOut, kRetry };

bool IsPassingEnumerateResult(std::string_view text) {
  constexpr std::string_view kPrefix = "ALLOY_ENUM_RESULT ";
  if (!text.starts_with(kPrefix)) {
    return false;
  }
  const auto json = CefParseJSON(std::string(text.substr(kPrefix.size())),
                                 JSON_PARSER_RFC);
  if (!json || json->GetType() != VTYPE_DICTIONARY) {
    return false;
  }
  auto dict = json->GetDictionary();
  return dict && dict->GetType("ok") == VTYPE_BOOL && dict->GetBool("ok");
}

StdinCommand ParseStdinCommand(const std::string& line) {
  std::istringstream input(line);
  std::string op;
  input >> op;
  if (op == "action") {
    std::string name;
    input >> name;
    return {StdinCommandKind::kAction, std::move(name)};
  }
  if (op == "close") {
    return {StdinCommandKind::kClose, {}};
  }
  return {};
}

TeardownStep DecideTeardownStep(bool has_fixture, bool settled, int attempts) {
  if (!has_fixture || settled) {
    return TeardownStep::kCloseOk;
  }
  return attempts <= 0 ? TeardownStep::kCloseTimedOut : TeardownStep::kRetry;
}

bool EvaluateProbePass(bool cef_called,
                       bool result,
                       bool fixture_faulted,
                       bool teardown_timed_out) {
  return !cef_called && result && !fixture_faulted && !teardown_timed_out;
}

void StartTeardown(bool& started,
                   const std::function<void()>& unbind,
                   const std::function<void()>& await_settled) {
  if (std::exchange(started, true)) {
    return;
  }
  unbind();
  await_settled();
}

bool CheckStdinCloseAwaitsUnbound() {
  bool started = false;
  int unbind_requests = 0;
  bool waited_after_unbind = false;
  for (int i = 0; i < 2; ++i) {
    StartTeardown(started, [&] { ++unbind_requests; },
                  [&] { waited_after_unbind = unbind_requests == 1; });
  }
  return waited_after_unbind && unbind_requests == 1;
}

bool RunSelfTests() {
  cef_api_hash(CEF_API_VERSION, 0);
  if (!IsPassingEnumerateResult(
          R"(ALLOY_ENUM_RESULT {"mode":"granted","ok":true})")) {
    std::cerr << "FAIL: ok:true payload must pass\n";
    return false;
  }
  if (IsPassingEnumerateResult(
          R"(ALLOY_ENUM_RESULT {"mode":"granted","ok":false,"error":"denied"})")) {
    std::cerr << "FAIL: ok:false payload must fail\n";
    return false;
  }
  if (IsPassingEnumerateResult(R"(ALLOY_ENUM_RESULT {"mode":"granted"})")) {
    std::cerr << "FAIL: missing ok key must fail\n";
    return false;
  }
  if (IsPassingEnumerateResult(R"(ALLOY_ENUM_RESULT {"ok":1})") ||
      IsPassingEnumerateResult(R"(ALLOY_ENUM_RESULT {"ok":"true"})")) {
    std::cerr << "FAIL: non-boolean ok must fail\n";
    return false;
  }
  if (IsPassingEnumerateResult("ALLOY_ENUM_RESULT {malformed") ||
      IsPassingEnumerateResult("ALLOY_ENUM_RESULT []") ||
      IsPassingEnumerateResult(R"(OTHER {"ok":true})")) {
    std::cerr << "FAIL: malformed or non-object payload must fail\n";
    return false;
  }
  if (const auto cmd = ParseStdinCommand("action restore_base");
      cmd.kind != StdinCommandKind::kAction || cmd.arg != "restore_base") {
    std::cerr << "FAIL: action command parsing\n";
    return false;
  }
  if (ParseStdinCommand("close").kind != StdinCommandKind::kClose ||
      ParseStdinCommand("  close \r").kind != StdinCommandKind::kClose) {
    std::cerr << "FAIL: close command parsing\n";
    return false;
  }
  if (ParseStdinCommand("noop").kind != StdinCommandKind::kIgnore ||
      ParseStdinCommand("").kind != StdinCommandKind::kIgnore) {
    std::cerr << "FAIL: unknown command must be ignored\n";
    return false;
  }
  if (DecideTeardownStep(false, false, 0) != TeardownStep::kCloseOk ||
      DecideTeardownStep(true, true, 0) != TeardownStep::kCloseOk ||
      DecideTeardownStep(true, true, 5) != TeardownStep::kCloseOk) {
    std::cerr << "FAIL: settled or unbound teardown must close ok\n";
    return false;
  }
  if (DecideTeardownStep(true, false, 1) != TeardownStep::kRetry) {
    std::cerr << "FAIL: unsettled teardown with retries left must retry\n";
    return false;
  }
  if (DecideTeardownStep(true, false, 0) != TeardownStep::kCloseTimedOut) {
    std::cerr << "FAIL: exhausted teardown retries must record timeout\n";
    return false;
  }
  if (!CheckStdinCloseAwaitsUnbound()) {
    std::cerr << "FAIL: stdin close must await settlement after unbinding\n";
    return false;
  }
  if (!EvaluateProbePass(false, true, false, false)) {
    std::cerr << "FAIL: clean probe must pass\n";
    return false;
  }
  if (EvaluateProbePass(true, true, false, false) ||
      EvaluateProbePass(false, false, false, false) ||
      EvaluateProbePass(false, true, true, false) ||
      EvaluateProbePass(false, true, false, true)) {
    std::cerr << "FAIL: any failure condition must fail probe\n";
    return false;
  }
  return true;
}

class Task final : public CefTask {
 public:
  explicit Task(std::function<void()> run) : run_(std::move(run)) {}
  void Execute() override { run_(); }

 private:
  std::function<void()> run_;
  IMPLEMENT_REFCOUNTING(Task);
};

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
    browser_ = browser;
    if (close_requested_) {
      BeginTeardown(browser);
      return;
    }
    if (mode_ != "unbound") {
      auto fixture = CefRefPtr<alloy_fixture::EnumerateCapture>(
          new alloy_fixture::EnumerateCapture(mode_));
      if (!fixture->Attach(AlloyCaptureBindBrowser(browser, fixture))) {
        std::cerr << "Enumerate binding failed\n";
        browser->GetHost()->CloseBrowser(true);
        return;
      }
      std::lock_guard lock(mutex_);
      fixture_ = std::move(fixture);
    }
    browser->GetHost()->SetFocus(true);
    browser->GetMainFrame()->LoadURL(url_);
  }

  bool OnRequestMediaAccessPermission(
      CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, const CefString&, uint32_t,
      CefRefPtr<CefMediaAccessCallback>) override {
    std::cerr << "Unexpected CEF media permission handler invocation\n";
    std::lock_guard lock(mutex_);
    cef_called_ = true;
    return false;
  }

  bool OnShowPermissionPrompt(CefRefPtr<CefBrowser>, uint64_t,
                              const CefString&, uint32_t,
                              CefRefPtr<CefPermissionPromptCallback>) override {
    std::cerr << "Unexpected CEF permission prompt\n";
    std::lock_guard lock(mutex_);
    cef_called_ = true;
    return false;
  }

  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t,
                        const CefString& message, const CefString&, int) override {
    const auto text = message.ToString();
    std::cerr << "console: " << text << '\n';
    if (text.starts_with("ALLOY_ENUM_START ")) {
      alloy_fixture::WriteLine(text);
      return true;
    }
    if (!text.starts_with("ALLOY_ENUM_RESULT ")) {
      return false;
    }
    alloy_fixture::WriteLine(text);
    const bool passing = IsPassingEnumerateResult(text);
    {
      std::lock_guard lock(mutex_);
      result_ = !cef_called_ && passing;
    }
    BeginTeardown(browser);
    return true;
  }

  void RunStdinCommand(const std::string& line) {
    const auto cmd = ParseStdinCommand(line);
    if (cmd.kind == StdinCommandKind::kAction) {
      CefRefPtr<alloy_fixture::EnumerateCapture> fixture;
      {
        std::lock_guard lock(mutex_);
        fixture = fixture_;
      }
      const bool ok = fixture && fixture->RunAction(cmd.arg);
      alloy_fixture::WriteLine(std::string("ALLOY_ENUM_ACK ") + cmd.arg + " " +
                               (ok ? "ok" : "fail"));
    } else if (cmd.kind == StdinCommandKind::kClose) {
      CefRefPtr<Client> self(this);
      CefPostTask(TID_UI, new Task([self] { self->CloseOnUI(); }));
    }
  }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 640, 480);
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&,
               const void*, int, int) override {}
  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    closing_ = true;
    browser_ = nullptr;
    CefQuitMessageLoop();
  }
  bool passed() const {
    std::lock_guard lock(mutex_);
    return EvaluateProbePass(cef_called_, result_,
                             fixture_ && fixture_->faulted(),
                             teardown_timed_out_);
  }
  bool closing() const { return closing_; }

 private:
  void CloseOnUI() {
    close_requested_ = true;
    if (!closing_ && browser_) {
      BeginTeardown(browser_);
    }
  }

  void BeginTeardown(CefRefPtr<CefBrowser> browser) {
    if (closing_) {
      return;
    }
    CefRefPtr<alloy_fixture::EnumerateCapture> fixture;
    {
      std::lock_guard lock(mutex_);
      fixture = fixture_;
    }
    StartTeardown(teardown_started_, [&] {
      if (fixture) {
        fixture->Unbind();
      }
    }, [&] { AwaitSettled(browser, 100); });
  }

  void AwaitSettled(CefRefPtr<CefBrowser> browser, int attempts) {
    if (closing_) {
      return;
    }
    CefRefPtr<alloy_fixture::EnumerateCapture> fixture;
    {
      std::lock_guard lock(mutex_);
      fixture = fixture_;
    }
    const auto step = DecideTeardownStep(
        fixture != nullptr, fixture ? fixture->settled() : true, attempts);
    if (step == TeardownStep::kCloseOk) {
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    if (step == TeardownStep::kCloseTimedOut) {
      std::cerr << "Enumerate teardown timed out waiting for OnUnbound\n";
      {
        std::lock_guard lock(mutex_);
        teardown_timed_out_ = true;
      }
      browser->GetHost()->CloseBrowser(true);
      return;
    }
    CefRefPtr<Client> self(this);
    CefPostDelayedTask(
        TID_UI,
        new Task([self, browser, attempts] {
          self->AwaitSettled(browser, attempts - 1);
        }),
        50);
  }

  const std::string url_;
  const std::string mode_;
  mutable std::mutex mutex_;
  CefRefPtr<CefBrowser> browser_;
  CefRefPtr<alloy_fixture::EnumerateCapture> fixture_;
  std::atomic<bool> closing_{false};
  bool close_requested_ = false;
  bool teardown_started_ = false;
  bool cef_called_ = false;
  bool result_ = false;
  bool teardown_timed_out_ = false;
  IMPLEMENT_REFCOUNTING(Client);
};

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--self-test") {
    return RunSelfTests() ? 0 : 1;
  }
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
  std::thread reader([client] {
    std::string input;
    while (!client->closing()) {
      pollfd fd{STDIN_FILENO, POLLIN, 0};
      const int ready = poll(&fd, 1, 20);
      if (ready <= 0) {
        continue;
      }
      char buffer[1024];
      const ssize_t size = read(STDIN_FILENO, buffer, sizeof(buffer));
      if (size <= 0) {
        break;
      }
      input.append(buffer, size);
      for (auto nl = input.find('\n'); nl != std::string::npos;
           nl = input.find('\n')) {
        client->RunStdinCommand(input.substr(0, nl));
        input.erase(0, nl + 1);
      }
    }
  });
  CefWindowInfo info;
  info.SetAsWindowless(kNullWindowHandle);
  info.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
  if (CefBrowserHost::CreateBrowser(info, client, "about:blank",
                                    CefBrowserSettings{}, nullptr, nullptr)) {
    CefRunMessageLoop();
  }
  reader.join();
  CefShutdown();
  return client->passed() ? 0 : 1;
}
