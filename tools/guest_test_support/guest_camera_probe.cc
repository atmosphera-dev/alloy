// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>

#include "include/alloy/alloy_guest_session.h"
#include "include/alloy/alloy_guest_stream.h"
#include "include/cef_app.h"
#include "include/cef_parser.h"
#include "include/cef_task.h"
#include "capture_fixture.h"

namespace {
void Print(const char* event, uint64_t document = 0, const CefString& value = {}) {
  auto result = CefDictionaryValue::Create();
  result->SetString("event", event);
  result->SetString("document", std::to_string(document));
  result->SetString("value", value);
  auto json = CefValue::Create();
  json->SetDictionary(result);
  alloy_fixture::WriteLine("CAPTURE_EVENT " +
                           CefWriteJSON(json, JSON_WRITER_DEFAULT).ToString());
}

class Probe final : public AlloyGuestSessionHandler,
                    public AlloyGuestViewHandler,
                    public AlloyGuestStreamHandler {
 public:
  bool Start() {
    auto settings = AlloyCreateGuestSettings("memory", "keep", "unavailable", true, "");
    session_ = AlloyStartGuestSession(settings, this);
    return !!session_;
  }

  void OnPrepared(CefRefPtr<AlloyGuestSession> session,
                  CefRefPtr<AlloyGuestProtection> protection,
                  CefRefPtr<AlloyGuestCapabilities>) override {
    Print("filesystem", 0, protection->GetFilesystem());
    Print("sandbox", 0, protection->GetSandbox());
    Print("scratch", 0, protection->GetScratchBacking());
    if (protection->GetFilesystem() != "unavailable" || !session->Accept()) {
      Print("error", 0, "PREPARED admission");
      session->Close();
    }
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session,
                      const CefString& state) override {
    Print("state", 0, state);
    if (state == "ACTIVE" && !session->CreateView(640, 480, this)) {
      Print("error", 0, "CreateView");
    }
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    Print("closed", 0, reason);
    closed_ = true;
  }
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    {
      std::lock_guard lock(mutex_);
      view_ = std::move(view);
    }
    Print("ready");
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView> view, uint64_t document,
                      const CefString& title) override {
    Print("title", document, title);
    const std::string text = title.ToString();
    constexpr std::string_view kPrefix = "ALLOY_CAMERA_";
    if (!text.starts_with(kPrefix)) return;
    const std::string action = text.substr(kPrefix.size());
    if (action.starts_with("RESULT ")) {
      if (auto bound = fixture()) CefPostTask(TID_UI, new ControlTask(bound, document, "VERIFY"));
      return;
    }
    // View handler callbacks aren't on the fixture's UI sequence.
    if (auto bound = fixture()) {
      CefPostTask(TID_UI, new ControlTask(bound, document, action));
    } else {
      Print("error", document, "control " + action);
    }
  }

  class ControlTask final : public CefTask {
   public:
    ControlTask(CefRefPtr<alloy_fixture::NumberedCapture> fixture,
                uint64_t document, std::string action)
        : fixture_(fixture), document_(document), action_(std::move(action)) {}
    void Execute() override {
      const bool ok = fixture_->Control(action_);
      if (action_ == "VERIFY") Print("verify", document_, ok ? "ok" : "failed");
      else if (!ok) Print("error", document_, "control " + action_);
    }
   private:
    const CefRefPtr<alloy_fixture::NumberedCapture> fixture_;
    const uint64_t document_;
    const std::string action_;
    IMPLEMENT_REFCOUNTING(ControlTask);
  };
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t,
                            uint64_t document, int status) override {
    Print("load", document, std::to_string(status));
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString& reason) override {
    Print("view-closed", 0, reason);
  }

  void OnConfigured(uint64_t generation, int, int, double) override {
    Print("configured", 0, std::to_string(generation));
  }
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    if (frame->GetSurface() == 0 && frame->GetDocumentId() != frame_document_) {
      frame_document_ = frame->GetDocumentId();
      Print("frame", frame_document_, std::to_string(frame->GetGeneration()));
    }
  }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction> receipt) override {
    Print("interaction", receipt->GetDocumentId(), receipt->GetOutcome());
  }
  void OnPopup(bool, const CefRect&, uint64_t) override {}
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup> popup, const CefString&,
                    const CefString&, int, bool, const CefRect&) override { popup->Deny(); }
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnCursor(int, CefRefPtr<CefBinaryValue>, int, int, int, int, double, uint64_t) override {}
  void OnImeBounds(const CefRange&, const std::vector<CefRect>&, uint64_t) override {}
  void OnUnavailable() override { Print("error", 0, "stream unavailable"); }
  void OnClosed() override { Print("stream-closed"); }

  void Command(const std::string& line) {
    std::istringstream input(line);
    std::string op;
    input >> op;
    CefRefPtr<AlloyGuestView> view;
    {
      std::lock_guard lock(mutex_);
      view = view_;
    }
    if (op == "close") {
      session_->Close();
    } else if (!view) {
      Print("error", 0, "view unavailable");
    } else if (op == "navigate") {
      std::string url;
      input >> url;
      if (!view->Navigate(url)) Print("error", 0, "Navigate");
    } else if (op == "bind") {
      std::string mode;
      input >> mode;
      auto options = alloy_fixture::CameraProbeOptions(mode);
      if (auto rebound = alloy_fixture::ReboundMode(mode); !rebound.empty()) {
        // After the binding's OnUnbound, bind the view again
        // (Clarification 8); the page then captures from the new binding.
        CefRefPtr<Probe> self(this);
        options.after_unbound = [self, rebound] { self->Command("bind " + rebound); };
      }
      auto fixture = CefRefPtr<alloy_fixture::NumberedCapture>(
          new alloy_fixture::NumberedCapture(std::move(options)));
      const bool ok = fixture->Attach(AlloyCaptureBindGuestView(view, fixture));
      {
        std::lock_guard lock(mutex_);
        fixture_ = fixture;
      }
      Print("bound", 0, ok ? "ok" : "failed");
    } else if (op == "stream") {
      auto stream = view->GetStream();
      if (!stream || !stream->Start(this, 2, 8 * 1024 * 1024) ||
          !stream->Configure(640, 480, 1, 30)) Print("error", 0, "Start");
    } else if (op == "click") {
      auto stream = view->GetStream();
      uint64_t document = 0;
      uint64_t geometry = 0;
      input >> document >> geometry;
      if (!stream || !stream->SendFocus("app", document, geometry, true, 1) ||
          !stream->SendPointer("app", document, geometry, 0, 24, 24, "down", 0, 1, 0, 2) ||
          !stream->SendPointer("app", document, geometry, 0, 24, 24, "up", 0, 1, 0, 3)) {
        Print("error", 0, "click queue");
      }
    }
  }

  bool closed() const { return closed_; }
  CefRefPtr<alloy_fixture::NumberedCapture> fixture() {
    std::lock_guard lock(mutex_);
    return fixture_;
  }

 private:
  std::mutex mutex_;
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<alloy_fixture::NumberedCapture> fixture_;
  std::atomic<bool> closed_{false};
  uint64_t frame_document_ = 0;  // Stream callback sequence only.
  IMPLEMENT_REFCOUNTING(Probe);
};

}  // namespace

int main(int argc, char** argv) {
  CefMainArgs args(argc, argv);
  if (int result = CefExecuteProcess(args, nullptr, nullptr); result >= 0) return result;
  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  if (!CefInitialize(args, settings, nullptr, nullptr)) return 1;
  CefRefPtr<Probe> probe = new Probe;
  if (!probe->Start()) return 2;
  std::string input;
  bool eof = false;
  bool hold = false;
  while (!probe->closed()) {
    if (!hold) CefDoMessageLoopWork();
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    if (!eof && poll(&fd, 1, 2) > 0) {
      char buffer[4096];
      ssize_t size = read(STDIN_FILENO, buffer, sizeof(buffer));
      if (size <= 0) {
        eof = true;
        hold = false;
        probe->Command("close");
      } else {
        input.append(buffer, size);
        for (auto newline = input.find('\n'); newline != std::string::npos;
             newline = input.find('\n')) {
          const auto command = input.substr(0, newline);
          if (command == "hold" || command == "release") {
            hold = command == "hold";
            Print(command.c_str());
          } else {
            probe->Command(command);
          }
          input.erase(0, newline + 1);
        }
      }
    } else if (eof) {
      poll(nullptr, 0, 2);
    }
  }
  CefDoMessageLoopWork();
  probe = nullptr;
  CefShutdown();
  return 0;
}
