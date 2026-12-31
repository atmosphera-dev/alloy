// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Synthetic app-side public SDK consumer. No internal/native AX headers.
#include "include/alloy/alloy_guest_session.h"
#include "include/cef_api_hash.h"
#include "include/cef_parser.h"
#include <atomic>
#include <condition_variable>
#include <charconv>
#include <chrono>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace {
std::mutex output_mutex;
void Event(const char* name, CefRefPtr<CefDictionaryValue> details = nullptr) {
  if (!details) details = CefDictionaryValue::Create();
  details->SetString("event", name);
  auto value = CefValue::Create(); value->SetDictionary(details);
  std::lock_guard guard(output_mutex);
  std::cout << "GUEST_AX_EVENT " << CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString() << std::endl;
}
// Starts every endpoint of a view in OnReady, right behind a navigation, and
// reports what each one delivers for the page. |url| is empty for a popup: its
// page navigates by itself.
class Starts final : public AlloyGuestViewHandler, public AlloyGuestStreamHandler,
                     public AlloyGuestAccessibilityHandler, public AlloyGuestIntegrationHandler,
                     public AlloyGuestMediaHandler {
 public:
  Starts(std::string name, std::string url) : name_(std::move(name)), url_(std::move(url)) {}
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    stream_ = view->GetStream(); ax_ = view->GetAccessibility();
    auto integration = view->GetIntegration(); auto media = view->GetMedia();
    if (!url_.empty()) view->Navigate(url_);
    const bool queued = stream_ && stream_->Start(this, 2, 32 * 1024 * 1024) &&
        stream_->Configure(640, 480, 1, 30) && ax_ && ax_->Start(this) &&
        integration && integration->Start(this) &&
        media && media->Start(this, 48000, CEF_CHANNEL_LAYOUT_STEREO, 480, 64, 1024 * 1024);
    if (!queued) OnUnavailable();
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t, const CefString& title) override {
    auto data = CefDictionaryValue::Create(); data->SetString("title", title); Report("start-title", data);
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t, uint64_t document, int status) override {
    auto data = CefDictionaryValue::Create(); data->SetString("document", std::to_string(document));
    data->SetInt("status", status); Report("start-load", data);
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&, bool, bool, bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString&) override {
    std::lock_guard guard(mutex_); stream_ = nullptr; ax_ = nullptr;
  }
  void OnConfigured(uint64_t generation, int width, int height, double) override {
    auto data = CefDictionaryValue::Create(); data->SetString("geometry", std::to_string(generation));
    data->SetInt("width", width); data->SetInt("height", height); Report("start-configured", data);
  }
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    { std::lock_guard guard(mutex_); if (frame->GetDocumentId() <= pictured_) return; pictured_ = frame->GetDocumentId(); }
    auto data = CefDictionaryValue::Create(); data->SetString("document", std::to_string(frame->GetDocumentId()));
    Report("start-frame", data);
    Act();
  }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction>) override {}
  void OnPopup(bool, const CefRect&, uint64_t) override {}
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup> popup, const CefString&, const CefString&,
                    int, bool, const CefRect&) override { popup->Attach(640, 480, 1, new Starts("popup", "")); }
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnCursor(int, CefRefPtr<CefBinaryValue>, int, int, int, int, double, uint64_t) override {}
  void OnImeBounds(const CefRange&, const std::vector<CefRect>&, uint64_t) override {}
  // The tree is there when it holds a button. A page's "Open popup" button is
  // pressed; in every other page a click with the right button asks for a menu.
  void OnUpdate(CefRefPtr<CefDictionaryValue> update) override {
    auto trees = update->GetList("trees");
    for (size_t i = 0; trees && i < trees->GetSize(); ++i) {
      auto tree = trees->GetDictionary(i);
      auto nodes = tree->GetList("nodes");
      for (size_t j = 0; nodes && j < nodes->GetSize(); ++j) {
        auto node = nodes->GetDictionary(j);
        if (node->GetString("role") != "button") continue;
        std::lock_guard guard(mutex_);
        button_ = CefDictionaryValue::Create();
        for (const char* key : {"document", "geometry"}) button_->SetString(key, update->GetString(key));
        button_->SetString("tree", tree->GetString("id"));
        button_->SetString("tree_generation", tree->GetString("generation"));
        button_->SetInt("node", node->GetInt("id"));
        button_->SetString("node_generation", node->GetString("generation"));
        button_->SetString("name", node->GetString("name"));
      }
    }
    Act();
  }
  void OnMenuRequest(CefRefPtr<AlloyGuestMenuRequest>) override { Report("start-menu"); }
  void OnClipboardRequest(CefRefPtr<AlloyGuestClipboardRequest>) override {}
  void OnDragRequest(CefRefPtr<AlloyGuestDragRequest>) override {}
  void OnFullscreenRequest(CefRefPtr<AlloyGuestFullscreenRequest>) override {}
  void OnFullscreenChanged(uint64_t, uint64_t, bool) override {}
  void OnDragOperationChanged(int, uint64_t) override {}
  void OnRequestEnded(uint64_t, const CefString&) override {}
  void OnFileSelection(CefRefPtr<AlloyGuestFileSelection>) override {}
  void OnDownloadProgress(const CefString&, const CefString&, int64_t, int64_t) override {}
  void OnAudioPacket(CefRefPtr<AlloyGuestAudioPacket>) override {}
  void OnStreamState(const CefString& state, uint64_t) override {
    if (state == "configured") Report("start-media");
  }
  void OnClockSample(int64_t, uint64_t, uint64_t) override {}
  void OnUnavailable() override { Report("start-unavailable"); }
  void OnClosed() override { Report("start-endpoint-closed"); }

 private:
  static uint64_t Number(CefRefPtr<CefDictionaryValue> data, const char* key) {
    return std::stoull(data->GetString(key).ToString());
  }
  void Report(const char* name, CefRefPtr<CefDictionaryValue> data = nullptr) {
    if (!data) data = CefDictionaryValue::Create();
    data->SetString("view", name_); Event(name, data);
  }
  void Act() {
    std::lock_guard guard(mutex_);
    const uint64_t document = button_ ? Number(button_, "document") : 0;
    if (!document || document != pictured_ || acted_ == document || !stream_) return;
    acted_ = document;
    auto data = CefDictionaryValue::Create(); data->SetString("name", button_->GetString("name"));
    data->SetString("document", button_->GetString("document"));
    Report("start-tree", data);
    const uint64_t geometry = Number(button_, "geometry");
    if (button_->GetString("name") == "Open popup") {
      ax_->SendAction("app", document, geometry, button_->GetString("tree"), Number(button_, "tree_generation"),
                      button_->GetInt("node"), Number(button_, "node_generation"), "default", "", 0, 0, 1);
      return;
    }
    stream_->SendPointer("app", document, geometry, 0, 300, 300, "down", 2, 1, 0, 1);
    stream_->SendPointer("app", document, geometry, 0, 300, 300, "up", 2, 1, 0, 1);
  }
  const std::string name_, url_;
  std::mutex mutex_;
  CefRefPtr<AlloyGuestStream> stream_;
  CefRefPtr<AlloyGuestAccessibility> ax_;
  CefRefPtr<CefDictionaryValue> button_;
  uint64_t pictured_ = 0, acted_ = 0;
  IMPLEMENT_REFCOUNTING(Starts);
};
// Gives the page's edits a clipboard with one text, once the test releases it.
class Edits final : public AlloyGuestIntegrationHandler {
 public:
  bool Release(const CefString& text) {
    CefRefPtr<AlloyGuestClipboardRequest> read;
    { std::lock_guard guard(mutex_); read = std::exchange(read_, nullptr); }
    const auto bytes = text.ToString();
    return read && read->CompleteRead(CefBinaryValue::Create(bytes.data(), bytes.size()), "", 0, 0);
  }
  void OnClipboardRequest(CefRefPtr<AlloyGuestClipboardRequest> request) override {
    if (request->IsSequenceQuery()) request->CompleteSequence("00000000000000010000000000000001");
    else if (!request->IsRead()) request->Deny();
    else if (request->GetRequestedFormat() == "@types") request->CompleteTypes({"text/plain"});
    else {
      { std::lock_guard guard(mutex_); read_ = request; }
      Event("read-held");
    }
  }
  void OnMenuRequest(CefRefPtr<AlloyGuestMenuRequest>) override {}
  void OnDragRequest(CefRefPtr<AlloyGuestDragRequest>) override {}
  void OnFullscreenRequest(CefRefPtr<AlloyGuestFullscreenRequest>) override {}
  void OnFullscreenChanged(uint64_t, uint64_t, bool) override {}
  void OnDragOperationChanged(int, uint64_t) override {}
  void OnRequestEnded(uint64_t, const CefString&) override {}
  void OnFileSelection(CefRefPtr<AlloyGuestFileSelection>) override {}
  void OnDownloadProgress(const CefString&, const CefString&, int64_t, int64_t) override {}
  void OnUnavailable() override { Event("unavailable"); }
  void OnClosed() override { Event("endpoint-closed"); }

 private:
  std::mutex mutex_;
  CefRefPtr<AlloyGuestClipboardRequest> read_;
  IMPLEMENT_REFCOUNTING(Edits);
};
class App final : public AlloyGuestSessionHandler, public AlloyGuestViewHandler,
                  public AlloyGuestAccessibilityHandler, public AlloyGuestStreamHandler {
 public:
  App(std::string navigate_first, bool start_late, bool partial_trees)
      : navigate_first_(std::move(navigate_first)), start_late_(start_late), partial_trees_(partial_trees) {}
  bool Start() {
    auto settings = AlloyCreateGuestSettings("memory", "keep", "unavailable", true, "");
    auto session = AlloyStartGuestSession(settings, this);
    if (!session) return false;
    std::lock_guard guard(mutex_); session_ = session; return true;
  }
  void OnPrepared(CefRefPtr<AlloyGuestSession> session, CefRefPtr<AlloyGuestProtection>,
                    CefRefPtr<AlloyGuestCapabilities> capabilities) override {
    { std::lock_guard guard(mutex_); session_ = session; }
    auto data = CefDictionaryValue::Create();
    data->SetBool("accessibility", capabilities->IsAvailable("accessibility"));
    Event("prepared", data); session->Accept();
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session, const CefString& state) override {
    if (state != "ACTIVE") return;
    if (navigate_first_.empty()) session->CreateView(800, 600, this);
    else session->CreateView(640, 480, new Starts("app", navigate_first_));
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    auto data = CefDictionaryValue::Create(); data->SetString("reason", reason); Event("closed", data);
    std::lock_guard guard(mutex_);
    closed_ = true; session_ = nullptr; view_ = nullptr; stream_ = nullptr; ax_ = nullptr; cv_.notify_all();
  }
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    auto stream = view->GetStream(); auto ax = view->GetAccessibility();
    { std::lock_guard guard(mutex_); view_ = view; stream_ = stream; ax_ = ax; }
    if (!stream || !ax || !stream->Start(this, 2, 32 * 1024 * 1024) || (!start_late_ && !ax->Start(this)))
      Event("unavailable");
    Event("ready");
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t document, const CefString& title) override {
    auto data = CefDictionaryValue::Create(); data->SetString("document", std::to_string(document));
    data->SetString("title", title); Event("title", data);
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t request,
                            uint64_t document, int status) override {
    auto data = CefDictionaryValue::Create(); data->SetString("document", std::to_string(document));
    data->SetString("request", std::to_string(request));
    data->SetInt("status", status); Event("load", data);
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString&) override { Event("view-closed"); }
  void OnUpdate(CefRefPtr<CefDictionaryValue> update) override {
    ++updates_;
    std::this_thread::sleep_for(std::chrono::milliseconds(nap_));
    if (only_count_) return;
    if (summarize_) Event("update-summary", Summary(update));
    else Event("update", update);
  }
  bool AcceptsPartialTrees() override { return partial_trees_; }
  void OnUnavailable() override { Event("unavailable"); }
  void OnClosed() override { Event("endpoint-closed"); }
  void OnConfigured(uint64_t generation, int width, int height, double scale) override {
    auto data = CefDictionaryValue::Create();
    data->SetString("geometry", std::to_string(generation)); data->SetDouble("scale", scale);
    data->SetInt("width", width); data->SetInt("height", height); Event("configured", data);
  }
  // Pictures are only counted. In counting mode a new color of the first pixel is told, too.
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    ++pictures_;
    int pixel = 0;
    if (!only_count_ || frame->ReadPixels(&pixel, sizeof(pixel), 0) != sizeof(pixel) ||
        std::exchange(pixel_, pixel) == pixel) return;
    auto data = CefDictionaryValue::Create(); data->SetInt("pixel", pixel);
    data->SetString("at_us", Now()); Event("pixel", data);
  }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction> receipt) override {
    auto data = receipt->GetDetails();
    data->SetString("id", std::to_string(receipt->GetId()));
    data->SetString("source", receipt->GetSource()); data->SetString("kind", receipt->GetKind());
    data->SetString("document", std::to_string(receipt->GetDocumentId()));
    data->SetString("geometry", std::to_string(receipt->GetGeneration()));
    data->SetString("capture_us", std::to_string(receipt->GetAppCaptureTimeUs()));
    data->SetString("dispatch_us", std::to_string(receipt->GetDispatchTimeUs()));
    data->SetString("outcome", receipt->GetOutcome()); Event("interaction", data);
  }
  void OnPopup(bool visible, const CefRect& bounds, uint64_t generation) override {
    auto data = CefDictionaryValue::Create(); data->SetBool("visible", visible);
    data->SetString("geometry", std::to_string(generation));
    data->SetInt("x", bounds.x); data->SetInt("y", bounds.y);
    data->SetInt("width", bounds.width); data->SetInt("height", bounds.height); Event("popup", data);
  }
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup> popup, const CefString&, const CefString&,
                    int, bool, const CefRect&) override { popup->Deny(); }
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnCursor(int, CefRefPtr<CefBinaryValue>, int, int, int, int, double, uint64_t) override {}
  void OnImeBounds(const CefRange&, const std::vector<CefRect>&, uint64_t) override {}
  bool Command(CefRefPtr<CefDictionaryValue> data) {
    CefRefPtr<AlloyGuestView> view; CefRefPtr<AlloyGuestStream> stream;
    CefRefPtr<AlloyGuestAccessibility> ax; CefRefPtr<AlloyGuestSession> session;
    { std::lock_guard guard(mutex_); view = view_; stream = stream_; ax = ax_; session = session_; }
    std::string operation = data->GetString("op").ToString();
    const std::string asked = Now();
    bool ok = false;
    uint64_t id = 0;
    if (operation == "quit") {
      if (session) session->Close();
      std::unique_lock lock(mutex_); cv_.wait(lock, [this] { return closed_; });
      return false;
    }
    if (operation == "navigate" && view) {
      id = view->Navigate(data->GetString("url"));
      ok = id != 0;
    }
    else if (operation == "back" && view) { id = view->GoBack(); ok = id != 0; }
    else if (operation == "stop" && view) { view->Stop(); ok = true; }
    else if (operation == "start-accessibility" && ax) ok = ax->Start(this);
    else if (operation == "count") { only_count_ = data->GetBool("on"); ok = true; }
    else if (operation == "summarize") { summarize_ = data->GetBool("on"); ok = true; }
    else if (operation == "nap") { nap_ = data->GetInt("ms"); ok = true; }
    else if (operation == "resync" && ax) ok = ax->Resync();
    else if (operation == "pause" && ax) ok = ax->Pause();
    else if (operation == "resume" && ax) ok = ax->Resume();
    else if (operation == "configure" && stream)
      ok = stream->Configure(data->GetInt("width"), data->GetInt("height"), data->GetDouble("scale"), 30);
    else if (operation == "action" && ax) {
      id = ax->SendAction(data->GetString("source"), Number(data, "document"), Number(data, "geometry"),
          data->GetString("tree"), Number(data, "tree_generation"), data->GetInt("node"),
          Number(data, "node_generation"), data->GetString("action"), data->GetString("value"),
          data->GetInt("anchor"), data->GetInt("focus"), Number(data, "capture_us"));
      ok = id != 0;
    } else if (operation == "focus" && stream) {
      id = stream->SendFocus("app", Number(data, "document"), Number(data, "geometry"),
          data->HasKey("focused") ? data->GetBool("focused") : true, 10); ok = id != 0;
    } else if (operation == "wheel" && stream) {
      id = stream->SendWheel("app", Number(data, "document"), Number(data, "geometry"), 0,
          data->HasKey("x") ? data->GetInt("x") : 300, data->HasKey("y") ? data->GetInt("y") : 300,
          0, data->GetInt("delta"), 0, 11); ok = id != 0;
    } else if (operation == "text" && stream) {
      id = stream->CommitText("app", Number(data, "document"), Number(data, "geometry"),
          data->GetString("text"), CefRange(-1, -1), 0, 13); ok = id != 0;
    } else if (operation == "key" && stream) {
      CefKeyEvent key;
      key.type = data->GetBool("up") ? KEYEVENT_KEYUP : KEYEVENT_RAWKEYDOWN;
      key.modifiers = data->GetInt("modifiers"); key.windows_key_code = data->GetInt("key");
      key.native_key_code = data->GetInt("native");
      id = stream->SendKey("app", Number(data, "document"), Number(data, "geometry"), key, 14); ok = id != 0;
    } else if (operation == "start-edits" && view) {
      integration_ = view->GetIntegration(); ok = integration_ && integration_->Start(edits_);
    } else if (operation == "edit" && integration_) {
      id = integration_->Edit(Number(data, "document"), Number(data, "geometry"), data->GetInt("command"), "app", 15);
      ok = id != 0;
    } else if (operation == "release-read") {
      ok = edits_->Release(data->GetString("text"));
    } else if (operation == "pointer" && stream) {
      id = stream->SendPointer("app", Number(data, "document"), Number(data, "geometry"), data->GetInt("surface"),
          data->GetInt("x"), data->GetInt("y"), data->GetString("action"), 0, 1, 0, 12); ok = id != 0;
    }
    auto result = CefDictionaryValue::Create(); result->SetString("op", operation);
    result->SetBool("ok", ok); result->SetString("id", std::to_string(id));
    result->SetString("at_us", asked);
    result->SetInt("updates", updates_); result->SetInt("pictures", pictures_);
    Event("queued", result);
    return true;
  }
 private:
  static std::string Now() {
    return std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  }
  // What an update carries, without its content: for a page with many updates.
  static CefRefPtr<CefDictionaryValue> Summary(CefRefPtr<CefDictionaryValue> update) {
    auto value = CefValue::Create(); value->SetDictionary(update);
    auto data = CefDictionaryValue::Create();
    data->SetInt("bytes", static_cast<int>(CefWriteJSON(value, JSON_WRITER_DEFAULT).size()));
    data->SetBool("snapshot", update->GetBool("snapshot"));
    data->SetString("sequence", update->GetString("sequence"));
    data->SetString("coalesced_updates",
                    update->HasKey("coalesced_updates") ? update->GetString("coalesced_updates") : "0");
    auto ids = CefListValue::Create();
    auto trees = update->GetList("trees");
    for (size_t i = 0; trees && i < trees->GetSize(); ++i) ids->SetString(i, trees->GetDictionary(i)->GetString("id"));
    data->SetList("trees", ids);
    return data;
  }
  static uint64_t Number(CefRefPtr<CefDictionaryValue> data, const char* key) {
    auto text = data->GetString(key).ToString();
    uint64_t result = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
    return parsed.ec == std::errc() && parsed.ptr == text.data() + text.size() ? result : 0;
  }
  const std::string navigate_first_;
  const bool start_late_;  // Accessibility starts by command, not in OnReady.
  const bool partial_trees_;
  std::mutex mutex_; std::condition_variable cv_;
  bool closed_ = false;
  std::atomic<bool> summarize_ = false, only_count_ = false;
  std::atomic<int> updates_ = 0, pictures_ = 0;
  std::atomic<int> nap_ = 0;  // How long the app takes for each update, in ms.
  int pixel_ = 0;  // Used by the stream's sequence only.
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<AlloyGuestStream> stream_;
  CefRefPtr<AlloyGuestAccessibility> ax_;
  // Used by the command loop only.
  CefRefPtr<AlloyGuestIntegration> integration_;
  const CefRefPtr<Edits> edits_ = new Edits;
  IMPLEMENT_REFCOUNTING(App);
};
}
int main(int argc, char** argv) {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::string(hash) != CEF_API_HASH_PLATFORM) return 2;
  bool start_late = false, partial_trees = false;
  std::string navigate_first;
  for (int i = 1; i < argc; ++i) {
    const std::string option = argv[i];
    if (option == "--start-late") start_late = true;
    else if (option == "--partial-trees") partial_trees = true;
    else if (option == "--navigate-first" && i + 1 < argc) navigate_first = argv[++i];
    else return 2;
  }
  CefRefPtr<App> app = new App(navigate_first, start_late, partial_trees);
  if (!app->Start()) return 3;
  std::string line;
  while (std::getline(std::cin, line)) {
    auto parsed = CefParseJSON(line, JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) { Event("invalid-command"); continue; }
    if (!app->Command(parsed->GetDictionary())) return 0;
  }
  auto quit = CefDictionaryValue::Create(); quit->SetString("op", "quit"); app->Command(quit);
  return 0;
}
