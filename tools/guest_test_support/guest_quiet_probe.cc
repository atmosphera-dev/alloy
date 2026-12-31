// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// An app with any number of guest sessions that stays quiet itself: no CEF start,
// no message loop, no timer. guest_quiet_probe.py drives it and looks from outside
// at what the guests do while nobody uses them, and how they answer after that.
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "include/alloy/alloy_guest_session.h"
#include "include/cef_api_hash.h"

namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kLost = std::chrono::seconds(20);  // An answer that never comes.
constexpr int kWidth = 640, kHeight = 480;
constexpr int kPaint = 50, kDownload = 150, kDialog = 250, kSound = 350;  // Rows of the page.

int64_t Micros(Clock::duration time) {
  return std::chrono::duration_cast<std::chrono::microseconds>(time).count();
}
void Print(const std::string& event, const std::string& fields = {}) {
  static std::mutex mutex;
  std::lock_guard lock(mutex);
  std::cout << "QUIET_EVENT {\"event\":\"" << event << "\"" << fields << "}" << std::endl;
}
std::string Field(const char* name, int64_t value) {
  return ",\"" + std::string(name) + "\":" + std::to_string(value);
}

// Takes the bytes of a download and forgets them.
class Sink final : public AlloyGuestFile {
 public:
  CefString GetIdentifier() override { return identity_; }
  void GetAncestorIdentifiers(std::vector<CefString>&) override {}
  CefString GetName() override { return "download.bin"; }
  bool IsDirectory() override { return false; }
  bool CanRead() override { return true; }
  bool CanWrite() override { return true; }
  uint64_t GetSize() override { return 0; }
  int64_t GetModifiedTimeMs() override { return 1; }
  CefString GetMimeType() override { return "application/octet-stream"; }
  void OnOperation(CefRefPtr<AlloyGuestFileOperation> operation) override {
    const std::string kind = operation->GetKind();
    if (kind == "permission") operation->CompleteRelation(true, {});
    else if (kind == "open-write") operation->CompleteEntries({new Sink});
    else operation->Complete();
  }

 private:
  const CefString identity_ = AlloyCreateGuestFileIdentity();
  IMPLEMENT_REFCOUNTING(Sink);
};

class Guest final : public AlloyGuestSessionHandler, public AlloyGuestViewHandler,
                    public AlloyGuestStreamHandler, public AlloyGuestIntegrationHandler,
                    public AlloyGuestAccessibilityHandler, public AlloyGuestMediaHandler {
 public:
  explicit Guest(int number) : number_(number) {}

  bool Open() {
    auto settings = AlloyCreateGuestSettings("memory", "keep", "data-writes-denied", false, "");
    auto session = settings ? AlloyStartGuestSession(settings, this) : nullptr;
    if (!session) return false;
    std::unique_lock lock(mutex_);
    session_ = session;
    return Wait(lock, [this] { return ready_ || ended_; }) && ready_;
  }
  // Each of these returns the time until the answer was here, or a negative value.
  int64_t Go(const std::string& url, bool picture) {
    const auto begin = Clock::now();
    std::unique_lock lock(mutex_);
    auto view = view_;
    painted_ = 0;
    lock.unlock();
    const uint64_t request = view ? view->Navigate(url) : 0;
    lock.lock();
    if (!request || !Wait(lock, [&] { return done_ >= request; }) || status_ != 200) return -1;
    const auto loaded = Clock::now();
    // The next click has to meet this page, so its picture has to be here in any case.
    if (!Wait(lock, [&] { return painted_ == document_; })) return -1;
    return Micros((picture ? Clock::now() : loaded) - begin);
  }
  int64_t Paint() {
    std::unique_lock lock(mutex_);
    const uint32_t before = color_;
    return Click(lock, kPaint, [&] { return color_ != before; });
  }
  int64_t Download() {
    std::unique_lock lock(mutex_);
    downloaded_ = false;
    return Click(lock, kDownload, [&] { return downloaded_; });
  }
  int64_t Dialog() {
    std::unique_lock lock(mutex_);
    const auto title = title_;
    return Click(lock, kDialog, [&] { return title_ != title; });
  }
  int64_t Sound() {
    std::unique_lock lock(mutex_);
    const auto title = title_;
    return Click(lock, kSound, [&] { return title_ != title; });
  }
  int64_t Close() {
    const auto begin = Clock::now();
    std::unique_lock lock(mutex_);
    auto session = session_;
    lock.unlock();
    if (session) session->Close();
    lock.lock();
    const bool closed = Wait(lock, [this] { return ended_; });
    view_ = nullptr; stream_ = nullptr; media_ = nullptr; session_ = nullptr;
    return closed && reason_ == "closed" ? Micros(Clock::now() - begin) : -1;
  }
  bool Listen() {
    std::unique_lock lock(mutex_);
    stopped_ = false;
    return media_ && media_->Start(this, 48000, CEF_CHANNEL_LAYOUT_STEREO, 480, 16, 1 << 20);
  }
  bool Leave() {
#if defined(ALLOY_WITHOUT_STOP)
    return false;
#else
    CefRefPtr<AlloyGuestMedia> media;
    { std::lock_guard lock(mutex_); media = media_; }
    if (!media || !media->Stop()) return false;
    std::unique_lock lock(mutex_);
    return Wait(lock, [this] { return stopped_; });
#endif
  }
  bool Attach() {
#if defined(ALLOY_WITHOUT_STOP)
    return false;
#else
    std::lock_guard lock(mutex_);
    return media_ && media_->Attach(this);
#endif
  }
  int64_t Time() {
    std::unique_lock lock(mutex_);
    const auto before = samples_;
    const auto begin = Clock::now();
    return media_ && media_->SynchronizeClock() && Wait(lock, [&] { return samples_ != before; })
        ? Micros(Clock::now() - begin) : -1;
  }
  void Report() {
    std::lock_guard lock(mutex_);
    Print("sound", Field("guest", number_) + Field("packets", packets_) +
          Field("late", late_) + Field("backwards", backwards_) + Field("last_us", last_us_) +
          Field("generation", generation_) + Field("samples", samples_));
  }

  void OnPrepared(CefRefPtr<AlloyGuestSession> session, CefRefPtr<AlloyGuestProtection>,
                  CefRefPtr<AlloyGuestCapabilities>) override { session->Accept(); }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session, const CefString& state) override {
    if (state == "ACTIVE") session->CreateView(kWidth, kHeight, this);
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    Set([&] { ended_ = true; reason_ = reason.ToString(); });
  }
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    auto stream = view->GetStream();
    const bool started = stream && stream->Start(this, 3, 8 * 1024 * 1024) &&
        stream->Configure(kWidth, kHeight, 1, 60) &&
        view->GetAccessibility()->Start(this) && view->GetIntegration()->Start(this);
    Set([&] { view_ = view; stream_ = stream; media_ = view->GetMedia(); ready_ = started; });
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t, const CefString& title) override {
    Set([&] { title_ = title.ToString(); });
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t request, uint64_t document,
                            int status) override {
    if (request) Set([&] { done_ = request; document_ = document; status_ = status; });
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&, bool, bool,
                                bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString&) override {}

  void OnConfigured(uint64_t, int, int, double) override {}
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    uint32_t color = 0;
    if (frame->GetSurface() ||
        frame->ReadPixels(&color, sizeof(color), frame->GetStride() * kPaint + 4 * 20) != sizeof(color))
      return;
    Set([&] {
      painted_ = frame->GetDocumentId(); geometry_ = frame->GetGeneration(); color_ = color;
      ++frames_;
    });
  }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction>) override {}
  void OnPopup(bool, const CefRect&, uint64_t) override {}
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup> popup, const CefString&, const CefString&, int,
                    bool, const CefRect&) override { popup->Deny(); }
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnCursor(int, CefRefPtr<CefBinaryValue>, int, int, int, int, double, uint64_t) override {}
  void OnImeBounds(const CefRange&, const std::vector<CefRect>&, uint64_t) override {}

  void OnDownloadProgress(const CefString&, const CefString& state, int64_t, int64_t) override {
    if (state == "complete") Set([&] { downloaded_ = true; });
  }
  void OnFileSelection(CefRefPtr<AlloyGuestFileSelection> request) override {
    request->Complete({new Sink}, "app", 1);
  }
  void OnClipboardRequest(CefRefPtr<AlloyGuestClipboardRequest> request) override { request->Deny(); }
  void OnMenuRequest(CefRefPtr<AlloyGuestMenuRequest> request) override { request->Cancel("app", 1); }
  void OnDragRequest(CefRefPtr<AlloyGuestDragRequest>) override {}
  void OnFullscreenRequest(CefRefPtr<AlloyGuestFullscreenRequest>) override {}
  void OnDialogRequest(CefRefPtr<AlloyGuestDialogRequest> request) override {
    request->Accept("", "app", 1);
  }
  void OnFullscreenChanged(uint64_t, uint64_t, bool) override {}
  void OnDragOperationChanged(int, uint64_t) override {}
  void OnRequestEnded(uint64_t, const CefString&) override {}
  void OnUpdate(CefRefPtr<CefDictionaryValue>) override {}

  void OnAudioPacket(CefRefPtr<AlloyGuestAudioPacket> packet) override {
    Set([&] {
      ++packets_;
      if (stopped_) ++late_;
      if (packet->GetReferenceTimeUs() < last_us_) ++backwards_;
      last_us_ = packet->GetReferenceTimeUs();
      generation_ = packet->GetGeneration();
    });
  }
  void OnStreamState(const CefString& state, uint64_t) override {
    Set([&] { stopped_ = state == "stopped"; });
  }
  void OnClockSample(int64_t, uint64_t, uint64_t generation) override {
    if (generation) Set([&] { ++samples_; });
  }
  void OnUnavailable() override { Print("unavailable", Field("guest", number_)); }
  void OnClosed() override {}

 private:
  void Set(const std::function<void()>& change) {
    { std::lock_guard lock(mutex_); change(); }
    changed_.notify_all();
  }
  bool Wait(std::unique_lock<std::mutex>& lock, const std::function<bool()>& seen) {
    return changed_.wait_for(lock, kLost, seen);
  }
  int64_t Click(std::unique_lock<std::mutex>& lock, int y, const std::function<bool()>& seen) {
    if (!stream_) return -1;
    const auto begin = Clock::now();
    stream_->SendPointer("app", document_, geometry_, 0, 20, y, "down", 0, 1, 16, 1);
    stream_->SendPointer("app", document_, geometry_, 0, 20, y, "up", 0, 1, 0, 1);
    return Wait(lock, seen) ? Micros(Clock::now() - begin) : -1;
  }

  const int number_;
  std::mutex mutex_;
  std::condition_variable changed_;
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<AlloyGuestStream> stream_;
  CefRefPtr<AlloyGuestMedia> media_;
  bool ready_ = false, ended_ = false, downloaded_ = false, stopped_ = false;
  std::string reason_, title_;
  uint64_t done_ = 0, document_ = 0, painted_ = 0, geometry_ = 0;
  uint64_t last_us_ = 0, generation_ = 0;
  int64_t frames_ = 0, packets_ = 0, late_ = 0, backwards_ = 0, samples_ = 0;
  int status_ = 0;
  uint32_t color_ = 0;
  IMPLEMENT_REFCOUNTING(Guest);
};
}  // namespace

// One command per line, one answer per line: "<command> <guest> [url]".
int main() {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::string(hash) != CEF_API_HASH_PLATFORM) return 125;
  std::map<int, CefRefPtr<Guest>> guests;
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream input(line);
    std::string command, url;
    int number = 0;
    input >> command >> number >> url;
    int64_t time = -1;
    const auto begin = Clock::now();
    if (command == "open") {
      auto guest = CefRefPtr<Guest>(new Guest(number));
      guests[number] = guest;
      if (guest->Open() && guest->Go(url, true) >= 0) time = Micros(Clock::now() - begin);
    } else if (guests.contains(number)) {
      auto guest = guests[number];
      if (command == "go") time = guest->Go(url, false);
      else if (command == "paint") time = guest->Paint();
      else if (command == "download") time = guest->Download();
      else if (command == "dialog") time = guest->Dialog();
      else if (command == "play") time = guest->Sound();
      else if (command == "listen") time = guest->Listen() ? 0 : -1;
      else if (command == "leave") time = guest->Leave() ? 0 : -1;
      else if (command == "attach") time = guest->Attach() ? 0 : -1;
      else if (command == "clock") time = guest->Time();
      else if (command == "sound") { guest->Report(); time = 0; }
      else if (command == "close") { time = guest->Close(); guests.erase(number); }
    }
    Print("done", ",\"command\":\"" + command + "\"" + Field("guest", number) + Field("us", time));
  }
  bool clean = true;
  for (auto& [number, guest] : guests) clean = guest->Close() >= 0 && clean;
  guests.clear();
  Print("finished", clean ? ",\"clean\":true" : ",\"clean\":false");
  return clean ? 0 : 1;
}
