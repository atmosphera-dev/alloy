// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// A guest whose app reads each page in every way that it can: the pictures, the
// accessibility tree and the page itself. Uses the translated SDK only.
//
// adverts_probe <memory|stateless> <data directory or -> <ad blocking mode>
// Commands, one a line: view <name> <pictures> <tree, 2: partial ones> | go <view> <url> |
// control <view> <back|forward|reload|stop> | resync <view> | read <view> |
// nap <view> <ms> | open <view> <path> | close <view> | quit. Each event is a line of JSON.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "include/alloy/alloy_guest_accessibility.h"
#include "include/alloy/alloy_guest_devtools.h"
#include "include/alloy/alloy_guest_session.h"
#include "include/alloy/alloy_guest_stream.h"
#include "include/cef_api_hash.h"
#include "include/cef_parser.h"

namespace {
using Fields = CefRefPtr<CefDictionaryValue>;
constexpr int kAdvert = 10;  // A point inside the box of the advertisement.

void Emit(const std::string& event, const std::string& view, Fields fields = nullptr) {
  if (!fields) fields = CefDictionaryValue::Create();
  fields->SetString("event", event);
  fields->SetString("view", view);
  fields->SetDouble("ms", std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  auto value = CefValue::Create();
  value->SetDictionary(fields);
  std::printf("%s\n", CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString().c_str());
  std::fflush(stdout);
}

Fields Document(uint64_t document) {
  auto fields = CefDictionaryValue::Create();
  fields->SetDouble("document", static_cast<double>(document));
  return fields;
}

class View final : public AlloyGuestViewHandler,
                   public AlloyGuestStreamHandler,
                   public AlloyGuestAccessibilityHandler,
                   public AlloyGuestDevToolsHandler {
 public:
  View(std::string name, bool pictures, bool tree, bool partial_trees = false)
      : name_(std::move(name)), pictures_(pictures), tree_(tree), partial_trees_(partial_trees) {}
  CefRefPtr<AlloyGuestView> view() {
    std::lock_guard lock(mutex_);
    return view_;
  }
  // Why the page is read. The answer names it.
  enum Reason { kAsked = 1, kLoaded, kHidden };
  void Read(Reason reason) {
    const auto message = "{\"id\":" + std::to_string(reason) +
        R"js(,"method":"Runtime.evaluate","params":{"returnByValue":true,"expression":)js"
        R"js("JSON.stringify(typeof read === 'function' ? read() : null)"}})js";
    devtools_->SendMessage(message.data(), message.size());
  }
  // A page may open a window only when a person has asked for it.
  void Open(const std::string& path) {
    const auto message = R"js({"id":9,"method":"Runtime.evaluate","params":{"userGesture":true,"expression":)js"
        R"js("window.open(')js" + path + R"js(','p','width=640,height=480')"}})js";
    devtools_->SendMessage(message.data(), message.size());
  }
  void Go(uint64_t request) {
    auto fields = CefDictionaryValue::Create();
    fields->SetInt("request", static_cast<int>(request));
    Emit("asked", name_, fields);
  }
  void Resync() { ax_->Resync(); }
  // Makes an app that is slow to take each update of the tree.
  void Nap(int milliseconds) { nap_ = milliseconds; }

  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    if (pictures_) {
      view->GetStream()->Start(this, 6, 64 * 1024 * 1024);
      view->GetStream()->Configure(640, 480, 1, 30);
    }
    ax_ = view->GetAccessibility();
    if (tree_) ax_->Start(this);
    devtools_ = view->GetDevTools();
    devtools_->Start(this);
    { std::lock_guard lock(mutex_); view_ = view; }
    Emit("ready", name_);
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t, const CefString&) override {}
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t request, uint64_t document,
                            int status) override {
    auto fields = Document(document);
    fields->SetInt("request", static_cast<int>(request));
    fields->SetInt("status", status);
    Emit("load", name_, fields);
    if (status == 200) Read(kLoaded);
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString& url, bool, bool,
                                bool) override {
    auto fields = CefDictionaryValue::Create();
    fields->SetString("url", url);
    Emit("state", name_, fields);
  }
  void OnAdvertsHidden(CefRefPtr<AlloyGuestView>, uint64_t document) override {
    Emit("hidden", name_, Document(document));
    Read(kHidden);
    if (tree_) Resync();
  }
  void OnRendererGone(CefRefPtr<AlloyGuestView>, uint64_t document) override {
    Emit("gone", name_, Document(document));
  }
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString&) override {
    { std::lock_guard lock(mutex_); view_ = nullptr; }
    Emit("view-closed", name_);
  }

  void OnConfigured(uint64_t, int, int, double) override {}
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    auto fields = Document(frame->GetDocumentId());
    uint8_t pixel[4] = {};  // Blue, green, red, alpha. The box is magenta.
    frame->ReadPixels(pixel, sizeof(pixel), kAdvert * frame->GetStride() + kAdvert * sizeof(pixel));
    fields->SetBool("advert", pixel[0] > 200 && pixel[1] < 50 && pixel[2] > 200);
    fields->SetBool("marked", frame->HasAdvertsHidden());
    fields->SetDouble("captured", static_cast<double>(frame->GetCaptureTimeUs()));
    fields->SetDouble("reference", static_cast<double>(frame->GetReferenceTimeUs()));
    Emit("picture", name_, fields);
  }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction>) override {}
  void OnPopup(bool, const CefRect&, uint64_t) override {}
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup> popup, const CefString&, const CefString&, int, bool,
                    const CefRect&) override {
    popup->Attach(640, 480, 1, new View("popup", pictures_, false));
  }
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnCursor(int, CefRefPtr<CefBinaryValue>, int, int, int, int, double, uint64_t) override {}
  void OnImeBounds(const CefRange&, const std::vector<CefRect>&, uint64_t) override {}

  bool AcceptsPartialTrees() override { return partial_trees_; }
  void OnUpdate(CefRefPtr<CefDictionaryValue> update) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(nap_));
    const bool snapshot = update->GetBool("snapshot");
    if (snapshot) adverts_.clear();
    auto removed = update->GetList("removed");
    for (size_t i = 0; removed && i < removed->GetSize(); ++i) adverts_.erase(removed->GetString(i));
    auto fields = CefDictionaryValue::Create();
    fields->SetBool("page", false);
    auto trees = update->GetList("trees");
    for (size_t i = 0; trees && i < trees->GetSize(); ++i) {
      auto tree = trees->GetDictionary(i);
      auto nodes = tree->GetList("nodes");
      auto& adverts = adverts_[tree->GetString("id")];
      if (!tree->HasKey("partial")) adverts.clear();
      auto gone = tree->GetList("removed_nodes");
      for (size_t j = 0; gone && j < gone->GetSize(); ++j) adverts.erase(gone->GetInt(j));
      for (size_t j = 0; nodes && j < nodes->GetSize(); ++j) {
        auto node = nodes->GetDictionary(j);
        if (node->GetString("name").ToString().find("ADVERT") != std::string::npos) adverts.insert(node->GetInt("id"));
        else adverts.erase(node->GetInt("id"));
      }
      if (tree->GetString("id") == update->GetString("root_tree")) {
        fields->SetBool("page", true);  // The update has the tree of the page itself.
        fields->SetBool("loaded", tree->GetBool("loaded"));
      }
    }
    fields->SetDouble("document", std::stod(update->GetString("document").ToString()));
    fields->SetBool("snapshot", snapshot);
    fields->SetBool("coalesced", update->HasKey("coalesced_updates"));
    bool advert = false;
    for (const auto& [id, adverts] : adverts_) advert |= !adverts.empty();
    fields->SetBool("advert", advert);
    fields->SetInt("trees", static_cast<int>(adverts_.size()));
    Emit("tree", name_, fields);
  }

  void OnMessage(const void* message, size_t size) override {
    auto parsed = CefParseJSON(message, size, JSON_PARSER_RFC);
    auto reply = parsed && parsed->GetType() == VTYPE_DICTIONARY ? parsed->GetDictionary() : nullptr;
    const int id = reply ? reply->GetInt("id") : 0;
    if (id < kAsked || id > kHidden) return;
    auto result = reply->GetDictionary("result");
    if (!result || !result->GetDictionary("result")) return;
    auto fields = CefDictionaryValue::Create();
    static const std::string kReasons[] = {"asked", "loaded", "hidden"};
    fields->SetString("why", kReasons[id - 1]);
    fields->SetString("page", result->GetDictionary("result")->GetString("value"));
    Emit("read", name_, fields);
  }
  void OnUnavailable() override { Emit("unavailable", name_); }
  void OnClosed() override {}

 private:
  const std::string name_;
  const bool pictures_, tree_, partial_trees_;
  std::atomic<int> nap_ = 0;
  std::mutex mutex_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<AlloyGuestAccessibility> ax_;
  CefRefPtr<AlloyGuestDevTools> devtools_;
  std::map<std::string, std::set<int>> adverts_;  // The elements of each tree that show one.
  IMPLEMENT_REFCOUNTING(View);
};

class Applied final : public AlloyGuardUpdateCallback {
 public:
  void OnComplete(bool ok) override {
    auto fields = CefDictionaryValue::Create();
    fields->SetBool("ok", ok);
    Emit("active", "", fields);
  }

 private:
  IMPLEMENT_REFCOUNTING(Applied);
};

class Session final : public AlloyGuestSessionHandler {
 public:
  explicit Session(int mode) : mode_(mode) {}
  void OnPrepared(CefRefPtr<AlloyGuestSession> session, CefRefPtr<AlloyGuestProtection>,
                  CefRefPtr<AlloyGuestCapabilities>) override { session->Accept(); }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session, const CefString& state) override {
    if (state == "ACTIVE")
      session->SetAdblockMode(static_cast<alloy_adblock_mode_t>(mode_), new Applied);
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString&) override { Emit("closed", ""); }

 private:
  const int mode_;
  IMPLEMENT_REFCOUNTING(Session);
};
}  // namespace

int main(int argc, char** argv) {
  if (argc != 4) return 2;
  cef_api_hash(CEF_API_VERSION, 0);
  const std::string data = argv[2];
  auto settings = AlloyCreateGuestSettings(argv[1], "keep", "unavailable", true,
                                           data == "-" ? "" : data);
  CefRefPtr<AlloyGuestSession> session =
      settings ? AlloyStartGuestSession(settings, new Session(std::stoi(argv[3]))) : nullptr;
  if (!session) return 3;
  std::map<std::string, CefRefPtr<View>> views;
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream words(line);
    std::string verb, name, text;
    words >> verb >> name >> text;
    if (verb == "quit") break;
    if (verb == "view") {
      int tree = 0;
      words >> tree;
      views[name] = new View(name, text == "1", tree != 0, tree == 2);
      session->CreateView(640, 480, views[name]);
      continue;
    }
    auto view = views[name]->view();
    if (!view) continue;
    if (verb == "go") views[name]->Go(view->Navigate(text));
    else if (verb == "nap") views[name]->Nap(std::stoi(text));
    else if (verb == "resync") views[name]->Resync();
    else if (verb == "read") views[name]->Read(View::kAsked);
    else if (verb == "open") views[name]->Open(text);
    else if (verb == "close") view->Close();
    else if (text == "back") views[name]->Go(view->GoBack());
    else if (text == "forward") views[name]->Go(view->GoForward());
    else if (text == "reload") views[name]->Go(view->Reload(false));
    else if (text == "stop") view->Stop();
  }
  session->Close();
  std::getline(std::cin, line);  // Until the driver has seen the end.
  return 0;
}
