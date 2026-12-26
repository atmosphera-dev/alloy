// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// Standalone SDK consumer: open one self-hosted https: site in a protected
// guest although its certificate is not trusted. The app's rule is the site's
// name and its address in the home network; everything else stays refused.
// Compile strictly against an unpacked alloy-*-linux-x64 SDK archive, and run
// with the site's URL and address: guest_certificates https://nas.home 192.168.1.5
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

#include "include/alloy/alloy_guest_session.h"
#include "include/cef_api_hash.h"

namespace {

class Example final : public AlloyGuestSessionHandler,
                      public AlloyGuestViewHandler,
                      public AlloyGuestCertificateHandler {
 public:
  Example(std::string url, std::string address)
      : url_(std::move(url)), address_(std::move(address)) {}

  bool Run() {
    auto settings = AlloyCreateGuestSettings("memory", "keep",
                                             "data-writes-denied", false, "");
    if (!settings || !AlloyStartGuestSession(settings, this)) {
      return false;
    }
    // Every path below ends the session, and its OnClosed comes last.
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return closed_; });
    return loaded_;
  }

  // AlloyGuestCertificateHandler: this example decides at once. An app that
  // asks its user keeps |request| and answers later.
  void OnCertificateRequest(
      CefRefPtr<AlloyGuestSession>,
      CefRefPtr<AlloyGuestCertificateRequest> request) override {
    const std::string site = request->GetScheme().ToString() + "://" +
                             request->GetHost().ToString() + ":" +
                             std::to_string(request->GetPort());
    const std::string address = request->GetAddress().ToString();
    std::printf("%s at %s, error %d, SHA-256 %s\n", site.c_str(),
                address.empty() ? "an unknown address" : address.c_str(),
                request->GetError(),
                request->GetFingerprint().ToString().c_str());
    // An empty address is never a match. IsMainFrame keeps other pages from
    // opening the site: only the app navigates this view.
    const bool match = request->CanAccept() && request->IsMainFrame() &&
                       !address.empty() && address == address_;
    std::puts(match ? "Accepted" : "Refused");
    if (match) {
      request->Accept();
    } else {
      request->Refuse(true);
    }
  }
  void OnCertificateRequestWithdrawn(CefRefPtr<AlloyGuestSession>,
                                     uint64_t) override {}

  // AlloyGuestSessionHandler:
  void OnPrepared(CefRefPtr<AlloyGuestSession> session,
                  CefRefPtr<AlloyGuestProtection>,
                  CefRefPtr<AlloyGuestCapabilities> capabilities) override {
    if (!capabilities->IsAvailable("certificates") || !session->Accept()) {
      session->Close();
    }
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session,
                      const CefString& state) override {
    if (state != "ACTIVE") {
      return;
    }
    session_ = session;
    // Before the first view, so that nothing is refused earlier.
    if (!session->SetCertificateHandler(this) ||
        !session->CreateView(640, 480, this)) {
      session->Close();
    }
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    std::printf("Session closed: %s\n", reason.ToString().c_str());
    session_ = nullptr;
    std::lock_guard lock(mutex_);
    closed_ = true;
    changed_.notify_all();
  }

  // AlloyGuestViewHandler:
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    if (!view->Navigate(url_)) {
      session_->Close();
    }
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t,
                      const CefString& title) override {
    std::printf("Title: %s\n", title.ToString().c_str());
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t request,
                            uint64_t, int status) override {
    if (!request) {
      return;  // The page's own navigation.
    }
    std::printf("Completed with %d\n", status);
    loaded_ = status >= 200 && status < 300;
    session_->Close();
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString&) override {}

 private:
  const std::string url_;
  const std::string address_;
  // Used on the session's client sequence only, like every callback here.
  CefRefPtr<AlloyGuestSession> session_;
  bool loaded_ = false;
  std::mutex mutex_;
  std::condition_variable changed_;
  bool closed_ = false;
  IMPLEMENT_REFCOUNTING(Example);
};

}  // namespace

int main(int argc, char** argv) {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::strcmp(hash, CEF_API_HASH_PLATFORM) != 0) {
    std::fputs("SDK API hash mismatch\n", stderr);
    return 1;
  }
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <https url> <address>\n", argv[0]);
    return 2;
  }
  CefRefPtr<Example> example = new Example(argv[1], argv[2]);
  if (!example->Run()) {
    std::fputs("Guest certificates example failed\n", stderr);
    return 1;
  }
  std::printf("GUEST_CERTIFICATES_EXAMPLE_PASS %s\n", hash);
  return 0;
}
