// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Real SDK browser consumer; no Chromium-internal types cross the SDK boundary.
#include "include/alloy/alloy_profile.h"
#include "include/alloy/alloy_request_context.h"
#include "include/cef_api_hash.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_download_handler.h"
#include "include/cef_load_handler.h"
#include "include/cef_preference.h"
#include "include/base/cef_callback.h"
#include "include/cef_render_handler.h"
#include "include/wrapper/cef_closure_task.h"

#include <execinfo.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr char kPassword[] = "ENCRYPTED_CONTEXT_PASSWORD_32";
constexpr char kMetadataName[] = "ALLOY_NATIVE_PROFILE_METADATA_88";
constexpr const char* kMetadataKeys[] = {"profile.name", "profile.avatar_index",
    "profile.using_default_name", "profile.using_default_avatar"};
void Check(bool value, const char* message) {
  if (!value) { std::fprintf(stderr, "ENCRYPTED_FAIL %s\n", message); std::abort(); }
}
std::vector<std::string> Lines(const char* text) {
  std::vector<std::string> lines;
  std::istringstream input(text ? text : "");
  for (std::string line; std::getline(input, line);) if (!line.empty()) lines.push_back(line);
  return lines;
}
long long MillisecondsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}
class ContextReply final : public AlloyRequestContextCallback {
 public:
  using Done = std::function<void(alloy_site_settings_result_t, CefRefPtr<CefRequestContext>)>;
  explicit ContextReply(Done done) : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result, CefRefPtr<CefRequestContext> context) override {
    done_(result, context);
  }
 private:
  const Done done_;
  IMPLEMENT_REFCOUNTING(ContextReply);
};
class SettingsReply final : public AlloySiteSettingsCallback {
 public:
  using Done = std::function<void(alloy_site_settings_result_t, const std::vector<CefString>&)>;
  explicit SettingsReply(Done done) : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result, const std::vector<CefString>& values) override {
    done_(result, values);
  }
 private:
  const Done done_;
  IMPLEMENT_REFCOUNTING(SettingsReply);
};
class LockReply final : public AlloyProfileLockCallback {
 public:
  explicit LockReply(std::function<void(alloy_site_settings_result_t)> done) : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result) override { done_(result); }
 private:
  const std::function<void(alloy_site_settings_result_t)> done_;
  IMPLEMENT_REFCOUNTING(LockReply);
};
class DeleteReply final : public AlloyRecordDeletionCallback {
 public:
  explicit DeleteReply(std::function<void()> done = {}, bool any_result = false)
      : done_(std::move(done)), any_result_(any_result) {}
  void OnComplete(alloy_site_settings_result_t result, bool pending) override {
    std::printf("ENCRYPTED_EVENT {\"event\":\"deletion-result\",\"result\":%d,\"pending\":%s}\n",
                static_cast<int>(result), pending ? "true" : "false");
    // Damage can end a deletion too.
    if (any_result_ && result != ALLOY_SETTINGS_OK) return;
    Check(result == ALLOY_SETTINGS_OK && !pending, "live record deletion complete");
    std::puts("ENCRYPTED_EVENT {\"event\":\"deleted\"}");
    if (done_) done_();
  }
 private:
  const std::function<void()> done_;
  const bool any_result_;
  IMPLEMENT_REFCOUNTING(DeleteReply);
};
class RecordsReply final : public AlloySiteRecordsCallback {
 public:
  using Done = std::function<void(alloy_site_settings_result_t,
      const std::vector<CefRefPtr<AlloySiteRecord>>&)>;
  explicit RecordsReply(Done done) : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result,
      const std::vector<CefRefPtr<AlloySiteRecord>>& records) override { done_(result, records); }
 private:
  const Done done_;
  IMPLEMENT_REFCOUNTING(RecordsReply);
};
class DamageHandler final : public AlloyProfileLockHandler {
 public:
  explicit DamageHandler(std::function<void(alloy_site_settings_result_t)> locked) : locked_(std::move(locked)) {}
  void OnLocked(alloy_profile_lock_reason_t, alloy_site_settings_result_t result) override { locked_(result); }
  void OnLockTriggersChanged(int) override {}
 private:
  const std::function<void(alloy_site_settings_result_t)> locked_;
  IMPLEMENT_REFCOUNTING(DamageHandler);
};
class Consumer final : public CefApp, public CefBrowserProcessHandler, public CefClient,
                       public CefRenderHandler, public CefLifeSpanHandler, public CefDisplayHandler,
                       public CefLoadHandler, public CefRequestHandler, public CefDownloadHandler {
 public:
  Consumer(std::string phase, std::string path, std::string first, std::string second)
      : phase_(std::move(phase)), first_(std::move(first)), second_(std::move(second)),
        data_(phase_.starts_with("data-")), damaged_(phase_ == "data-damaged"),
        // A lock that gave up on a store is reported there and does not end the run.
        measured_(phase_ == "data-measured") {
    if (data_) {
      if (const char* reset = std::getenv("ALLOY_ENCRYPTED_RESET")) reset_ = reset;
      if (const char* password = std::getenv("ALLOY_ENCRYPTED_PASSWORD")) password_ = password;
      OpenDataProfiles(path);
      return;
    }
    const bool keyring = std::getenv("ALLOY_ENCRYPTED_KEYRING") != nullptr;
    int keyring_result = ALLOY_KEYRING_FAILED;
    profile_ = (phase_ == "write" || phase_ == "decay-seed" || phase_ == "decay-live") ? keyring ? AlloyCreateProfileWithKeyring(path, keyring_result)
        : AlloyCreateProfile(path, kPassword) : AlloyOpenProfile(path);
    Check(!!profile_, "profile create/open");
    if (phase_ != "write" && phase_ != "decay-seed" && phase_ != "decay-live" && phase_ != "locked") {
      const bool unlocked = keyring && phase_ != "wrong" ? profile_->UnlockWithKeyring() == ALLOY_KEYRING_OK :
          profile_->UnlockWithPassword(phase_ == "wrong" ? "wrong-password" : kPassword);
      Check(unlocked == (phase_ != "wrong"), "profile password result");
    }
    if (phase_ == "decay-read") {
      int64_t period = -1; int timebase = -1;
      Check(profile_->GetDecaySettings(period, timebase) && period == 6 &&
          timebase == ALLOY_DECAY_SINCE_LAST_VISIT, "persisted decay policy before native reads");
      std::puts("ENCRYPTED_EVENT {\"event\":\"decay-policy-reopened\",\"seconds\":6}");
    }
  }
  // A damaged profile may already refuse the password. Then there is nothing to run.
  bool refused() const { return refused_; }
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  bool OnBeforeDownload(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem>, const CefString&,
                        CefRefPtr<CefBeforeDownloadCallback> callback) override {
    const char* path = std::getenv("ALLOY_ENCRYPTED_DOWNLOAD");
    if (!path) return false;
    callback->Continue(path, false);
    return true;
  }
  void OnDownloadUpdated(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                         CefRefPtr<CefDownloadItemCallback>) override {
    if (!download_started_ && item->IsInProgress() && item->GetReceivedBytes() > 0) {
      download_started_ = true;
      std::puts("ENCRYPTED_EVENT {\"event\":\"download-started\"}");
    }
    if (!download_ended_ && !item->IsInProgress()) {
      download_ended_ = true;
      std::printf("ENCRYPTED_EVENT {\"event\":\"download-ended\",\"complete\":%s,\"bytes\":%lld}\n",
                  item->IsComplete() ? "true" : "false", static_cast<long long>(item->GetReceivedBytes()));
    }
  }
  // No test ends a renderer, so the browser did, or it crashed.
  void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus status, int code,
                                 const CefString&) override {
    std::printf("ENCRYPTED_EVENT {\"event\":\"renderer-gone\",\"status\":%d,\"code\":%d}\n",
                static_cast<int>(status), code);
  }
  // Every committed document of a page that navigates without a pause.
  void OnLoadStart(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, TransitionType) override {
    if (!damaged_ || !frame->IsMain()) return;
    const auto url = frame->GetURL().ToString();
    shown_[browser->GetIdentifier()] = url;
    if (url.find("/moving") != std::string::npos) ++moves_;
  }
  void OnLoadError(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, ErrorCode code,
                   const CefString&, const CefString& url) override {
    if (!damaged_ || !frame->IsMain() || code == ERR_ABORTED) return;
    std::printf("ENCRYPTED_EVENT {\"event\":\"load-error\",\"url\":\"%s\",\"code\":%d}\n",
                url.ToString().c_str(), static_cast<int>(code));
    PageDone(browser->GetIdentifier());
  }
  void ReleaseRuntime() {
    // Retained SDK objects must leave the live CEF runtime before CefShutdown.
    browsers_.clear();
    context_ = nullptr;
    other_context_ = nullptr;
    std::thread release([profile = std::move(profile_), other = std::move(other_profile_)]() mutable {
      profile = nullptr;
      other = nullptr;
    });
    release.join();
  }
  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override { rect = CefRect(0, 0, 1000, 700); }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&, const void*, int, int) override {}
  void OnContextInitialized() override {
    if (damaged_) {
      Check(profile_->SetAutoLock(0, new DamageHandler([self = CefRefPtr<Consumer>(this)](auto result) {
        if (!self->finishing_) self->Closed(result);
      })), "damage handler");
    }
    Check(AlloyCreateEncryptedRequestContext(profile_, nullptr, new ContextReply(
        [self = CefRefPtr<Consumer>(this)](auto result, auto context) { self->Created(result, context); })),
        "encrypted creation queued");
  }
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    browsers_.push_back(browser);
    if (data_) return;
    Check(browser->GetHost()->GetRequestContext()->IsSharingWith(context_), "actual browser context");
    std::printf("ENCRYPTED_EVENT {\"event\":\"browser-created\",\"id\":%d}\n", browser->GetIdentifier());
  }
  bool DoClose(CefRefPtr<CefBrowser> browser) override {
    if (data_) return false;
    const int id = browser->GetIdentifier();
    const auto control = close_controls_.find(id);
    const unsigned long sequence = control == close_controls_.end() ? 0 : control->second;
    if (control != close_controls_.end()) close_controls_.erase(control);
    std::printf("ENCRYPTED_EVENT {\"event\":\"close-vetoed\",\"id\":%d,\"sequence\":%lu}\n", id, sequence);
    // Deliberately retain the browser. Security retirement must bypass this
    // embedder veto, while an ordinary close is our positive control.
    return true;
  }
  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    ++closed_;
    std::printf("ENCRYPTED_EVENT {\"event\":\"browser-closed\",\"id\":%d}\n", browser->GetIdentifier());
    // Damage ended this page. Opening it again has to say so.
    if (damaged_ && !finishing_ && !quitting_ && profile_->GetState() == ALLOY_PROFILE_UNLOCKED) {
      const auto id = browser->GetIdentifier();
      if (const auto url = shown_[id]; !url.empty()) {
        CefPostTask(TID_UI, base::BindOnce([](CefRefPtr<Consumer> self, std::string url, int closed) {
          self->OpenSites(self->context_, {url}, "");
          self->PageDone(closed);
        }, CefRefPtr<Consumer>(this), url, id));
      } else {
        PageDone(id);
      }
    }
    // An ordinary quit: the pages close, no explicit profile lock is requested.
    if (drop_ && closed_ == static_cast<int>(browsers_.size())) {
      // The browsers let go of the context a little later than this.
      CefPostDelayedTask(TID_UI, base::BindOnce([](CefRefPtr<Consumer> self) {
        self->browsers_.clear();
        CefPostDelayedTask(TID_UI, base::BindOnce(&Consumer::Drop, self), 500);
      }, CefRefPtr<Consumer>(this)), 500);
    }
    if (quitting_ && closed_ == static_cast<int>(browsers_.size())) {
      std::puts("ENCRYPTED_EVENT {\"event\":\"quit\"}");
      CefQuitMessageLoop();
    }
  }
  /// Dispatch each identified SDK command once and verify its native completion receipts.
  void OnTitleChange(CefRefPtr<CefBrowser> browser, const CefString& title) override {
    const auto raw = title.ToString();
    const std::string prefix = "ALLOY_ENCRYPTED:";
    if (!raw.starts_with(prefix)) return;
    // Every page of a damaged profile says this for itself.
    if (damaged_ && raw == prefix + "1:done") {
      CefPostTask(TID_UI, base::BindOnce(&Consumer::PageDone, CefRefPtr<Consumer>(this), browser->GetIdentifier()));
      return;
    }
    const auto separator = raw.find(':', prefix.size());
    Check(separator != std::string::npos, "control sequence present");
    const auto serial = raw.substr(prefix.size(), separator-prefix.size());
    Check(!serial.empty() && serial.find_first_not_of("0123456789") == std::string::npos,
          "control sequence valid");
    const auto sequence = std::strtoul(serial.c_str(), nullptr, 10);
    Check(sequence != 0, "positive control sequence");
    // CEF also reports the current title when a child frame stops loading.
    // A driver command executes once, independent of notification replay.
    if (sequence <= last_control_) return;
    last_control_ = sequence;
    const auto value = prefix+raw.substr(separator+1);
    if (data_) {
      // A command can close the page whose title is being reported.
      CefPostTask(TID_UI, base::BindOnce(&Consumer::DataCommand, CefRefPtr<Consumer>(this),
                                         value.substr(prefix.size())));
      return;
    }
    if (value == "ALLOY_ENCRYPTED:close-control") {
      Check(phase_ == "live" || phase_ == "all-live" || phase_ == "decay-live", "live close control phase");
      Check(close_controls_.emplace(browser->GetIdentifier(), sequence).second, "one pending close control per browser");
      browser->GetHost()->CloseBrowser(true);
    }
    if (value == "ALLOY_ENCRYPTED:write") Write();
    if (value == "ALLOY_ENCRYPTED:read") Read();
    if (value == "ALLOY_ENCRYPTED:list-records") ListRecords();
    if (value == "ALLOY_ENCRYPTED:delete-all") {
      Check(phase_ == "all-live", "live delete-all phase");
      Check(profile_->DeleteAllSiteRecords(new DeleteReply([self = CefRefPtr<Consumer>(this)] {
        Check(self->closed_ == static_cast<int>(self->browsers_.size()),
              "all original profile documents retired before delete-all acknowledgement");
        self->ReadMetadata();
        Check(self->profile_->ListSiteRecords(new RecordsReply([self](auto status, const auto& records) {
          Check(status == ALLOY_SETTINGS_OK && records.empty(), "delete-all completion has empty catalogue");
          std::puts("ENCRYPTED_EVENT {\"event\":\"all-empty\",\"count\":0}");
          // The first callback's read precedes release. This subsequent queued
          // read follows release, so the fresh visits test the later generation
          // rather than racing the explicitly protected completion snapshot.
          Check(self->profile_->ListSiteRecords(new RecordsReply([self](auto result, const auto& empty) {
            Check(result == ALLOY_SETTINGS_OK && empty.empty(), "post-fence catalogue remains empty");
            self->CreateBrowserForSite(self->first_+"/page/after-all");
            self->CreateBrowserForSite(self->second_+"/page/after-all");
          })), "post-fence listing queued");
        })), "completion-time empty catalogue read queued");
      })), "live delete-all queued");
    }
    if (value == "ALLOY_ENCRYPTED:enable-decay") {
      Check(phase_ == "decay-seed" || phase_ == "decay-live", "decay phase");
      std::thread([profile = profile_] {
        int64_t period = -1; int timebase = -1;
        Check(profile->GetDecaySettings(period, timebase) && period == 0,
              "no built-in decay default");
        Check(profile->SetDecaySettings(6, ALLOY_DECAY_SINCE_LAST_VISIT), "decay setter durable");
        Check(!profile->SetDecaySettings(-1, ALLOY_DECAY_SINCE_LAST_VISIT), "negative decay refused");
        Check(!profile->SetDecaySettings(6, static_cast<alloy_decay_timebase_t>(9)), "unknown decay clock refused");
        Check(profile->GetDecaySettings(period, timebase) && period == 6 && timebase == ALLOY_DECAY_SINCE_LAST_VISIT,
              "decay policy readback");
        std::puts("ENCRYPTED_EVENT {\"event\":\"decay-enabled\",\"seconds\":6}");
      }).detach();
    }
    if (value == "ALLOY_ENCRYPTED:delete") {
      Check(phase_ == "live", "live delete phase");
      Check(profile_->DeleteSiteRecord(first_, new DeleteReply), "live delete queued");
    }
    if (value == "ALLOY_ENCRYPTED:recreate") {
      Check((phase_ == "live" || phase_ == "decay-live") && !recreated_, "fresh live navigation ordering");
      recreated_ = true;
      CreateBrowserForSite(first_+"/page/fresh");
    }
    if (value == "ALLOY_ENCRYPTED:finish" && !locking_) Finish();
  }
 private:
  void ListRecords(std::function<void()> done = {}) {
    Check(profile_->ListSiteRecords(new RecordsReply([this, done](auto status, const auto& records) {
      // A damaged profile can close meanwhile.
      if (damaged_ && status != ALLOY_SETTINGS_OK) return;
      Check(status == ALLOY_SETTINGS_OK, "public record listing completed");
      std::printf("ENCRYPTED_EVENT {\"event\":\"records\",\"records\":[");
      bool comma = false;
      for (const auto& record : records) {
        std::printf("%s{\"domain\":\"%s\",\"last_visit\":%lld,\"damaged\":%s}", comma ? "," : "",
            record->GetDomain().ToString().c_str(), static_cast<long long>(record->GetLastVisit()),
            record->IsDamaged() ? "true" : "false");
        comma = true;
      }
      std::puts("]}");
      if (done) done();
    })) || damaged_, "public record listing queued");
  }
  // Site-data phases: the page list comes from the driver and every page keeps
  // its own origin. Only public profile and context calls are used.
  void OpenDataProfiles(const std::string& path) {
    const char* other = std::getenv("ALLOY_ENCRYPTED_OTHER");
    const bool create = phase_ == "data-create";
    const auto open = [this, create](const std::string& target) {
      auto profile = create ? AlloyCreateProfile(target, password_) : AlloyOpenProfile(target);
      const auto start = std::chrono::steady_clock::now();
      const bool open = profile && (create || profile->UnlockWithPassword(password_));
      refused_ = damaged_ && !open;
      Check(open || refused_, "data profile unlocked");
      std::printf("ENCRYPTED_EVENT {\"event\":\"%s\",\"milliseconds\":%lld}\n",
                  open ? "unlocked" : "refused", MillisecondsSince(start));
      return profile;
    };
    profile_ = open(path);
    if (other) other_profile_ = open(other);
  }
  void OpenSites(CefRefPtr<CefRequestContext> context, const std::vector<std::string>& urls,
                 const std::string& suffix) {
    for (const auto& url : urls) {
      CefWindowInfo window;
      window.SetAsWindowless(0);
      window.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
      const bool created = CefBrowserHost::CreateBrowser(window, this, url + suffix, CefBrowserSettings(), nullptr, context);
      Check(created || damaged_, "data site browser");
      if (created) ++open_pages_;
    }
  }
  /// Every page of a damaged profile ends in one of three ways: it has reported, it was
  /// ended, or it could not be loaded. After the last one the user may start the damaged
  /// site again, and then the run is over.
  void PageDone(int browser) {
    if (!done_pages_.insert(browser).second || --open_pages_ > 0) return;
    if (!reset_.empty()) {
      Check(profile_->DeleteSiteRecord(first_, new DeleteReply([self = CefRefPtr<Consumer>(this),
          url = std::exchange(reset_, {})] { self->OpenSites(self->context_, {url}, ""); })), "damaged site deletion queued");
      return;
    }
    ListRecords([self = CefRefPtr<Consumer>(this)] { self->FinishData(); });
  }
  void OpenOther() {
    if (!other_profile_) return;
    Check(AlloyCreateEncryptedRequestContext(other_profile_, nullptr, new ContextReply(
        [self = CefRefPtr<Consumer>(this)](auto result, auto context) {
          Check(result == ALLOY_SETTINGS_OK && context && !context->IsSharingWith(self->context_),
                "second profile has its own context");
          self->other_context_ = context;
          self->OpenSites(context, {self->first_}, "?other-profile");
        })), "second profile context queued");
  }
  /// Run one ordered site-data command from the driver.
  void DataCommand(const std::string& command) {
    if (command == "second-context") {
      Check(AlloyCreateEncryptedRequestContext(profile_, nullptr, new ContextReply(
          [self = CefRefPtr<Consumer>(this)](auto result, auto context) {
            Check(result == ALLOY_SETTINGS_OK && context && context->IsSharingWith(self->context_),
                  "second context of one profile");
            self->OpenSites(context, {self->first_}, "?second-context");
          })), "second context queued");
    } else if (command == "second-tabs") {
      OpenSites(context_, Lines(std::getenv("ALLOY_ENCRYPTED_URLS")), "?second-tab");
    } else if (command == "list-records") {
      ListRecords();
    } else if (command == "session-only" || command == "session-only-off") {
      // The user keeps cookies and site storage of the second site for this session only.
      // A setting belongs to one port, but cookies are shared by all ports of a host,
      // and stored ones follow only the setting of the standard port.
      for (const auto& url : {second_, second_.substr(0, second_.rfind(':')) + "/"}) {
        context_->SetContentSetting(url, url, CEF_CONTENT_SETTING_TYPE_COOKIES,
            command == "session-only" ? CEF_CONTENT_SETTING_VALUE_SESSION_ONLY : CEF_CONTENT_SETTING_VALUE_ALLOW);
      }
      std::printf("ENCRYPTED_EVENT {\"event\":\"%s\"}\n", command.c_str());
    } else if (command == "list-embed") {
      // The first site may embed the second one as if it was visited itself.
      Check(AlloySetFirstPartyEmbeds(context_, first_, {second_}, new SettingsReply([](auto result, const auto&) {
        Check(result == ALLOY_SETTINGS_OK, "embedded site listed");
        std::puts("ENCRYPTED_EVENT {\"event\":\"embed-listed\"}");
      })), "embed list queued");
    } else if (command == "decay-policy") {
      std::thread([profile = profile_] {
        Check(profile->SetDecaySettings(2, ALLOY_DECAY_SINCE_LAST_VISIT), "data decay setting");
        std::puts("ENCRYPTED_EVENT {\"event\":\"decay-policy\"}");
      }).detach();
    } else if (command.starts_with("change-password")) {
      ChangePassword(command.substr(std::string("change-password").size()));
    } else if (command == "relock") {
      Relock();
    } else if (command == "delete") {
      Check(profile_->DeleteSiteRecord(first_, new DeleteReply({}, damaged_)) || damaged_, "data delete queued");
    } else if (command == "delete-and-lock") {
      // The lock does not wait, so it may cancel the deletion.
      Check(profile_->DeleteSiteRecord(first_, new DeleteReply({}, /*any_result=*/true)), "data delete queued");
      FinishData();
    } else if (command == "drop-and-lock" || command == "drop-and-delete") {
      drop_ = command == "drop-and-lock" ? &Consumer::LockWhileDropping : &Consumer::DeleteWhileDropping;
      for (const auto& browser : std::vector<CefRefPtr<CefBrowser>>(browsers_))
        browser->GetHost()->CloseBrowser(true);
    } else if (command == "delete-all") {
      // Every page closes, so no further command can arrive.
      Check(profile_->DeleteAllSiteRecords(new DeleteReply([self = CefRefPtr<Consumer>(this)] {
        self->FinishData();
      })), "data delete-all queued");
    } else if (command == "decay") {
      std::thread([self = CefRefPtr<Consumer>(this)] {
        Check(self->profile_->SetDecaySettings(2, ALLOY_DECAY_SINCE_LAST_VISIT), "data decay setting");
        CefPostTask(TID_UI, base::BindOnce(&Consumer::FinishAfterDecay, self));
      }).detach();
    } else if (command == "quit") {
      quitting_ = true;
      for (const auto& browser : std::vector<CefRefPtr<CefBrowser>>(browsers_))
        browser->GetHost()->CloseBrowser(true);
    } else if (command == "finish") {
      FinishData();
    } else {
      Check(false, "known data command");
    }
  }
  // |ending| locks the profile meanwhile: by the app on UI, by the app on another thread,
  // or by an event of the system, so many milliseconds after the call as follow a colon.
  // The process then ends after the call and the lock.
  void ChangePassword(const std::string& ending) {
    const char* next = std::getenv("ALLOY_ENCRYPTED_NEXT");
    Check(next, "next password");
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread([self = CefRefPtr<Consumer>(this), password = password_, next = std::string(next), ending, done] {
      const auto start = std::chrono::steady_clock::now();
      const auto result = self->profile_->ChangePassword(password, next);
      *done = true;
      const auto milliseconds = MillisecondsSince(start);
      CefPostTask(TID_UI, base::BindOnce([](CefRefPtr<Consumer> self, std::string next, bool ends,
                                           alloy_password_result_t result, long long milliseconds) {
        // For an unlock later in this process.
        if (result == ALLOY_PASSWORD_CHANGED) self->password_ = next;
        std::printf("ENCRYPTED_EVENT {\"event\":\"password-change\",\"result\":%d,\"milliseconds\":%lld}\n",
                    static_cast<int>(result), milliseconds);
        if (ends) self->ChangeOrLockEnded();
      }, self, next, !ending.empty(), result, milliseconds));
    }).detach();
    if (ending.empty()) {
      // The state says nothing of the call for as long as it runs.
      std::thread([profile = profile_, done] {
        bool only_unlocked = true;
        long looks = 0;
        for (; !*done; ++looks) only_unlocked &= profile->GetState() == ALLOY_PROFILE_UNLOCKED;
        std::printf("ENCRYPTED_EVENT {\"event\":\"password-change-state\",\"unlocked\":%s,\"looks\":%ld}\n",
                    only_unlocked ? "true" : "false", looks);
      }).detach();
      return;
    }
    const auto colon = ending.find(':');
    Check(colon != std::string::npos, "moment of the lock");
    CefPostDelayedTask(TID_UI, base::BindOnce(&Consumer::LockDuringChange, CefRefPtr<Consumer>(this),
                                             ending.substr(0, colon)), std::atoi(ending.c_str() + colon + 1));
  }
  void LockDuringChange(const std::string& ending) {
    const auto start = std::chrono::steady_clock::now();
    const auto locked = [self = CefRefPtr<Consumer>(this), start](auto result) {
      std::printf("ENCRYPTED_EVENT {\"event\":\"locked\",\"result\":%d,\"milliseconds\":%lld}\n",
                  static_cast<int>(result), MillisecondsSince(start));
      self->ChangeOrLockEnded();
    };
    if (ending == "-and-lock") {
      Check(profile_->LockAsync(new LockReply(locked)), "lock during a change accepted");
    } else if (ending == "-and-sleep") {
      Check(profile_->SetAutoLock(0, new DamageHandler(locked)), "sleep handler");
      Check(profile_->NotifyLockSignal(ALLOY_LOCK_SLEEP), "sleep during a change accepted");
    } else if (ending == "-and-block") {
      std::thread([locked, profile = profile_] {
        const bool done = profile->Lock();
        CefPostTask(TID_UI, base::BindOnce([](std::function<void(alloy_site_settings_result_t)> locked, bool done) {
          locked(done ? ALLOY_SETTINGS_OK : ALLOY_SETTINGS_IO);
        }, std::function<void(alloy_site_settings_result_t)>(locked), done));
      }).detach();
    } else {
      Check(false, "known ending of a change");
    }
  }
  void ChangeOrLockEnded() {
    if (++change_ends_ != 2) return;
    Check(profile_->GetState() == ALLOY_PROFILE_LOCKED, "locked after a change and a lock");
    CefQuitMessageLoop();
  }
  void Drop() { (this->*std::exchange(drop_, nullptr))(); }
  // Lets go of the context on another thread. That posts its end to browser UI, behind
  // every task that is waiting there now.
  void DropContextElsewhere() {
    std::thread([context = std::move(context_)]() mutable { context = nullptr; }).join();
    context_ = nullptr;
  }
  void LockWhileDropping() {
    FinishData();
    DropContextElsewhere();
  }
  void DeleteWhileDropping() {
    Check(profile_->DeleteSiteRecord(first_, new DeleteReply([self = CefRefPtr<Consumer>(this)] {
      self->FinishData();
    })), "data delete queued");
    // The key goes on another thread, and the next step waits here for browser UI.
    std::this_thread::sleep_for(std::chrono::seconds(1));
    DropContextElsewhere();
  }
  void FinishData() {
    // Damage closes the profile by itself, so this lock may come too late.
    if (damaged_ && profile_->GetState() != ALLOY_PROFILE_UNLOCKED) return;
    finishing_ = true;
    const auto start = std::chrono::steady_clock::now();
    Check(profile_->LockAsync(new LockReply([start, any_result = damaged_ || measured_](auto result) {
      std::printf("ENCRYPTED_EVENT {\"event\":\"locked\",\"result\":%d,\"milliseconds\":%lld}\n",
                  static_cast<int>(result), MillisecondsSince(start));
      // The driver judges the result of a damaged profile.
      Check(result == ALLOY_SETTINGS_OK || any_result, "data profile locked");
      CefQuitMessageLoop();
    })), "data lock queued");
  }
  /// Ends the process once a damaged profile has closed itself.
  void Closed(alloy_site_settings_result_t result) {
    if (closed_itself_) return;
    closed_itself_ = true;
    std::printf("ENCRYPTED_EVENT {\"event\":\"closed\",\"result\":%d,\"moves\":%d}\n",
                static_cast<int>(result), moves_);
    CefQuitMessageLoop();
  }
  /// Every site is older than the policy allows, so the list becomes empty.
  void FinishAfterDecay() {
    Check(profile_->ListSiteRecords(new RecordsReply([self = CefRefPtr<Consumer>(this)](auto result, const auto& records) {
      // A deletion that starts meanwhile supersedes the request.
      Check(result == ALLOY_SETTINGS_OK || result == ALLOY_SETTINGS_CANCELLED, "records listed during decay");
      if (result == ALLOY_SETTINGS_OK && records.empty()) self->FinishData();
      else CefPostDelayedTask(TID_UI, base::BindOnce(&Consumer::FinishAfterDecay, self), 100);
    })), "data record list queued");
  }
  void Relock() {
    const auto start = std::chrono::steady_clock::now();
    Check(profile_->LockAsync(new LockReply([start, self = CefRefPtr<Consumer>(this)](auto result) {
      std::printf("ENCRYPTED_EVENT {\"event\":\"relock\",\"result\":%d,\"milliseconds\":%lld}\n",
                  static_cast<int>(result), MillisecondsSince(start));
      Check(result == ALLOY_SETTINGS_OK || self->measured_, "relock locked");
      std::puts("ENCRYPTED_EVENT {\"event\":\"relock-locked\"}");
      // Unlocking blocks, so it never runs on browser UI.
      std::thread([self] {
        Check(self->profile_->UnlockWithPassword(self->password_), "relock unlocked");
        CefPostTask(TID_UI, base::BindOnce([](CefRefPtr<Consumer> self) {
          Check(AlloyCreateEncryptedRequestContext(self->profile_, nullptr, new ContextReply(
              [self](auto result, auto context) {
                Check(result == ALLOY_SETTINGS_OK && context, "relock context");
                self->context_ = context;
                self->OpenSites(context, Lines(std::getenv("ALLOY_ENCRYPTED_URLS")), "?relocked");
              })), "relock context queued");
        }, self));
      }).detach();
    })), "relock queued");
  }
  bool ContainsMetadata(CefRefPtr<CefValue> value) const {
    if (!value) return false;
    if (value->GetType() == VTYPE_STRING)
      return value->GetString().ToString().find(kMetadataName) != std::string::npos;
    if (value->GetType() == VTYPE_DICTIONARY) {
      auto dictionary = value->GetDictionary();
      std::vector<CefString> keys;
      Check(dictionary->GetKeys(keys), "native attributes dictionary keys");
      for (const auto& key : keys) if (ContainsMetadata(dictionary->GetValue(key))) return true;
    } else if (value->GetType() == VTYPE_LIST) {
      auto list = value->GetList();
      for (size_t i = 0; i < list->GetSize(); ++i) if (ContainsMetadata(list->GetValue(i))) return true;
    }
    return false;
  }
  void NoGlobalMetadata() const {
    auto manager = CefPreferenceManager::GetGlobalPreferenceManager();
    Check(manager && manager->HasPreference("profile.info_cache"), "native global catalogue registered");
    Check(!ContainsMetadata(manager->GetPreference("profile.info_cache")), "no retained private metadata in global catalogue");
  }
  void ReadMetadata() const {
    auto name = context_->GetPreference(kMetadataKeys[0]);
    auto avatar = context_->GetPreference(kMetadataKeys[1]);
    Check(name && name->GetType() == VTYPE_STRING && name->GetString() == kMetadataName,
          "native private profile name readback");
    Check(avatar && avatar->GetType() == VTYPE_INT && avatar->GetInt() == 7,
          "native private profile avatar readback");
    for (size_t i : {size_t{2}, size_t{3}}) {
      auto flag = context_->GetPreference(kMetadataKeys[i]);
      Check(flag && flag->GetType() == VTYPE_BOOL && !flag->GetBool(), "native private profile flag readback");
    }
  }
  void WriteMetadata() {
    for (size_t i = 0; i < 4; ++i) {
      Check(context_->HasPreference(kMetadataKeys[i]) && context_->CanSetPreference(kMetadataKeys[i]),
            "actual native metadata preference writable");
      auto value = CefValue::Create();
      if (i == 0) value->SetString(kMetadataName);
      else if (i == 1) value->SetInt(7);
      else value->SetBool(false);
      CefString error;
      Check(context_->SetPreference(kMetadataKeys[i], value, error), "native profile metadata write");
    }
    ReadMetadata();
    std::puts("ENCRYPTED_EVENT {\"event\":\"metadata-written\",\"fields\":4}");
  }
  void Created(alloy_site_settings_result_t result, CefRefPtr<CefRequestContext> context) {
    if (phase_ == "locked" || phase_ == "wrong") {
      Check(result == ALLOY_SETTINGS_CANCELLED && !context, "locked context refused");
      NoGlobalMetadata();
      std::puts("ENCRYPTED_EVENT {\"event\":\"metadata-refused\",\"fields\":4}");
      Check(profile_->GetFirstPartyEmbeds(first_, new SettingsReply(
          [](auto status, const auto& entries) {
            Check(status == ALLOY_SETTINGS_CANCELLED && entries.empty(), "locked list refused");
            std::puts("ENCRYPTED_EVENT {\"event\":\"refused\"}");
            CefQuitMessageLoop();
          })), "locked read queued");
      return;
    }
    // Without a context too the profile still has to end and to say why.
    if (damaged_ && result != ALLOY_SETTINGS_OK) return;
    Check(result == ALLOY_SETTINGS_OK && context && !context->IsGlobal(), "native encrypted context created");
    Check(context->GetCachePath().empty(), "no ordinary disk backing");
    if (data_) {
      context_ = context;
      OpenSites(context, Lines(std::getenv("ALLOY_ENCRYPTED_URLS")), "");
      OpenOther();
      return;
    }
    auto readable = context->GetPreference("homepage");
    Check(readable && readable->GetType() == VTYPE_STRING, "pre-lock native preference readable");
    context_ = context;
    CreateBrowserForSite(first_+"/page/a");
    CreateBrowserForSite(second_+"/page/b");
  }
  void CreateBrowserForSite(const std::string& url) {
    CefWindowInfo window;
    window.SetAsWindowless(0);
    window.runtime_style = CEF_RUNTIME_STYLE_ALLOY;
    CefBrowserSettings settings;
    Check(CefBrowserHost::CreateBrowser(window, this, url, settings, nullptr, context_), "site browser");
  }
  /// Seed real encrypted stores and native settings before deletion or decay proofs.
  void Write() {
    Check((phase_ == "write" || phase_ == "live" || phase_ == "all-live" || phase_ == "decay-seed" || phase_ == "decay-live") && browsers_.size() == 2 && !written_, "write command ordering");
    written_ = true;
    WriteMetadata();
    context_->SetContentSetting(first_, first_, CEF_CONTENT_SETTING_TYPE_GEOLOCATION, CEF_CONTENT_SETTING_VALUE_ALLOW);
    context_->SetContentSetting(second_, second_, CEF_CONTENT_SETTING_TYPE_GEOLOCATION, CEF_CONTENT_SETTING_VALUE_BLOCK);
    for (const auto& browser : browsers_) {
      const auto url = browser->GetMainFrame()->GetURL().ToString();
      browser->GetHost()->SetZoomLevel(url.starts_with(first_) ? 1.0 : 2.0);
    }
    Check(AlloySetFirstPartyEmbeds(context_, first_, {second_}, new SettingsReply(
        [self = CefRefPtr<Consumer>(this)](auto result, const auto&) {
          Check(result == ALLOY_SETTINGS_OK, "first list durable");
          Check(self->profile_->SetFirstPartyEmbeds(self->second_, {self->first_}, new SettingsReply(
              [](auto status, const auto&) {
                Check(status == ALLOY_SETTINGS_OK, "second list durable");
                std::puts("ENCRYPTED_EVENT {\"event\":\"written\"}");
              })), "second list queued");
        })), "first list queued");
  }
  void Read() {
    Check(!read_, "one read command");
    read_ = true;
    ReadMetadata();
    std::puts("ENCRYPTED_EVENT {\"event\":\"metadata-read\",\"fields\":4}");
    for (const auto& outer : {first_, second_}) {
      Check(profile_->GetFirstPartyEmbeds(outer, new SettingsReply(
          [outer, context = context_](auto status, const auto& values) {
            Check(status == ALLOY_SETTINGS_OK, "list read");
            Check(AlloyGetFirstPartyEmbeds(context, outer, new SettingsReply(
                [outer, expected = values](auto status, const auto& actual) {
                  Check(status == ALLOY_SETTINGS_OK && actual == expected, "context-profile-list-owner");
                  std::printf("ENCRYPTED_EVENT {\"event\":\"embeds\",\"outer\":\"%s\",\"count\":%zu,\"domain\":\"%s\"}\n",
                      outer.c_str(), actual.size(), actual.empty() ? "" : actual[0].ToString().c_str());
                })), "context list read queued");
          })), "list read queued");
    }
  }
  void Finish() {
    locking_ = true;
    Check(profile_->LockAsync(new LockReply([self = CefRefPtr<Consumer>(this)](auto result) {
      Check(result == ALLOY_SETTINGS_OK && self->profile_->GetState() == ALLOY_PROFILE_LOCKED,
            "key/native/cache lock completion");
      Check(self->closed_ == static_cast<int>(self->browsers_.size()), "every actual browser retired before lock completion");
      Check(!self->context_->GetPreference("homepage"), "old readable context preference refused");
      for (const char* key : kMetadataKeys)
        Check(!self->context_->GetPreference(key), "locked original native metadata getter refused");
      self->NoGlobalMetadata();
      std::puts("ENCRYPTED_EVENT {\"event\":\"metadata-revoked\",\"fields\":4}");
      Check(AlloyCreateEncryptedRequestContext(self->profile_, nullptr, new ContextReply(
          [](auto status, auto context) {
            Check(status == ALLOY_SETTINGS_CANCELLED && !context, "new locked context refused");
            std::puts("ENCRYPTED_EVENT {\"event\":\"locked\"}");
            CefQuitMessageLoop();
          })), "post-lock context request queued");
    })), "native lock queued");
  }
  const std::string phase_, first_, second_;
  const bool data_, damaged_, measured_;
  // Of the profiles in the site-data phases.
  std::string password_ = kPassword;
  int change_ends_ = 0;
  bool download_started_ = false, download_ended_ = false;
  void (Consumer::*drop_)() = nullptr;
  CefRefPtr<AlloyProfile> profile_, other_profile_;
  CefRefPtr<CefRequestContext> context_, other_context_;
  std::vector<CefRefPtr<CefBrowser>> browsers_;
  bool finishing_ = false, closed_itself_ = false;
  bool refused_ = false, quitting_ = false, written_ = false, read_ = false, locking_ = false, recreated_ = false;
  unsigned long last_control_ = 0;
  std::map<int, unsigned long> close_controls_;
  int closed_ = 0, moves_ = 0;
  // Of a damaged profile: what each page shows, and which pages have come to their end.
  std::map<int, std::string> shown_;
  std::set<int> done_pages_;
  int open_pages_ = 0;
  // What to open once the damaged site, which is the first one, has been deleted.
  std::string reset_;
  IMPLEMENT_REFCOUNTING(Consumer);
};
}  // namespace

// Set in the browser process, once no other end of the program is silent.
static std::atomic<bool> g_report_exit{false};

// The engine can end the process from inside, without a word and with code 0: it does
// so when the X server drops its connection. This definition is found before the one
// of the C library, so such an end always says where it came from.
extern "C" __attribute__((visibility("default"))) void _exit(int code) {
  if (g_report_exit.exchange(false)) {
    dprintf(STDOUT_FILENO, "ENCRYPTED_EVENT {\"event\":\"exit\",\"code\":%d}\n", code);
    void* frames[40];
    backtrace_symbols_fd(frames, backtrace(frames, 40), STDOUT_FILENO);
  }
  syscall(SYS_exit_group, code);
  __builtin_trap();
}

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  Check(cef_api_hash(CEF_API_VERSION, 0) != nullptr, "experimental API hash");
  CefMainArgs args(argc, argv);
  const int child = CefExecuteProcess(args, nullptr, nullptr);
  if (child >= 0) return child;
  g_report_exit = true;
  const char* phase = std::getenv("ALLOY_ENCRYPTED_PHASE");
  const char* path = std::getenv("ALLOY_ENCRYPTED_PATH");
  const char* first = std::getenv("ALLOY_ENCRYPTED_FIRST");
  const char* second = std::getenv("ALLOY_ENCRYPTED_SECOND");
  Check(phase && path && first && second, "fixture inputs");
  CefRefPtr<Consumer> consumer = new Consumer(phase, path, first, second);
  if (consumer->refused()) {
    consumer->ReleaseRuntime();
    std::puts("PASS encrypted-context-consumer");
    return 0;
  }
  CefSettings settings;
  settings.windowless_rendering_enabled = true;
  Check(CefInitialize(args, settings, consumer, nullptr), "CEF initialization");
  CefRunMessageLoop();
  std::puts("ENCRYPTED_EVENT {\"event\":\"loop-ended\"}");
  consumer->ReleaseRuntime();
  CefDoMessageLoopWork();
  CefShutdown();
  consumer = nullptr;
  g_report_exit = false;
  std::puts("PASS encrypted-context-consumer");
  return 0;
}
