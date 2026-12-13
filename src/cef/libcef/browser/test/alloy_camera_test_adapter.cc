// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <array>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "cef/include/internal/cef_export.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "content/browser/alloy_camera_capture.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_user_data.h"
#include "ui/gfx/color_space.h"

namespace {

using namespace alloy::capture;

constexpr char kDevice[] = "numbered-camera";
constexpr int kWidth = 160;
constexpr int kHeight = 96;
constexpr CameraFormat kFormat{{kWidth, kHeight, VideoPixelFormat::kNv12}, 10};
constexpr auto kFramePeriod = base::Milliseconds(100);

// Neutral chroma and four vertical luma bars encode the number in binary.
std::array<uint8_t, kWidth * kHeight> NumberedLuma(unsigned number) {
  std::array<uint8_t, kWidth * kHeight> result;
  for (int i = 0; i < kWidth * kHeight; ++i) {
    result[i] = (number & (1u << ((i % kWidth) / (kWidth / 4)))) ? 235 : 16;
  }
  return result;
}

class NumberedCamera final : public CameraProvider {
 public:
  NumberedCamera(content::WebContents& view, std::string_view mode)
      : view_(view.GetWeakPtr()), mode_(mode) {}

  void OnCaptureRequest(const CameraRequestInfo& info,
                        std::shared_ptr<CameraConsent> consent) override {
    ++requests_;
    if (mode_ == "consent-denied" || (mode_ == "stale" && requests_ > 1)) {
      consent->Deny();
    } else {
      CHECK(consent->Allow(kDevice));
    }
  }

  void OnCaptureRequestEnded(uint64_t id,
                             CameraRequestOutcome outcome,
                             CameraEndReason reason) override {
    outcomes_.push_back(outcome);
  }

  void OnStreamStart(const CameraStreamInfo& info,
                     scoped_refptr<CameraStreamStart> start) override {
    ++starts_;
    CHECK(!stream_);
    CHECK(info.device == kDevice && info.requested_format == kFormat);
    stream_ = info.owner.generation;
    std::cout << "ALLOY_LIFETIME_CAMERA_START " << stream_ << std::endl;
    // The start answer is applied asynchronously. The page asks us to start
    // sending only after it has opened the track and installed its observer.
    start->Started(kFormat, 3);
  }

  void OnStreamEnded(uint64_t id, CameraEndReason reason) override {
    CHECK(id == stream_);
    std::cout << "ALLOY_LIFETIME_CAMERA_END " << id << ' '
              << static_cast<int>(reason) << std::endl;
    timer_.Stop();
    stream_ = 0;
    endings_.push_back(reason);
  }

  void OnUnbound() override {
    CHECK(!stream_ && !timer_.IsRunning());
    view_ = nullptr;
  }

  bool Control(std::string_view action) {
    if (action == "VERIFY") {
      return Verify();
    }
    if (action == "ENDED") {
      return endings_.size() == 1;
    }
    if (!stream_ || !view_) {
      return false;
    }
    if (action == "START_FRAMES" && next_ == 1 && !timer_.IsRunning()) {
      timer_.Start(FROM_HERE, kFramePeriod, this, &NumberedCamera::NextFrame);
      return true;
    }
    if (action == "MUTE" && next_ == 6) {
      return content::SetAlloyCameraMuted(*view_, stream_, true);
    }
    if (action == "SUBMIT_MUTED") {
      return Send(15);
    }
    if (action == "UNMUTE") {
      return content::SetAlloyCameraMuted(*view_, stream_, false);
    }
    return action == "RESUME_FRAMES" && Send(6);
  }

 private:
  bool Verify() const {
    using Outcome = CameraRequestOutcome;
    if (mode_ == "unsupported-format" || mode_ == "mixed") {
      return requests_ == 0 && starts_ == 0 && outcomes_.empty();
    }
    if (mode_ == "consent-denied") {
      return requests_ == 1 && starts_ == 0 &&
             outcomes_ == std::vector{Outcome::kDenied};
    }
    if (mode_ == "stale") {
      return requests_ == 2 && starts_ == 1 && !stream_ &&
             outcomes_ == std::vector{Outcome::kAdmitted, Outcome::kDenied} &&
             endings_ == std::vector{CameraEndReason::kDocumentEnded};
    }
    return (mode_ == "capture" || mode_.starts_with("lifetime-")) &&
           requests_ == 1 && starts_ == 1 &&
           outcomes_ == std::vector{Outcome::kAdmitted};
  }

  bool Send(unsigned number) {
    const auto y = NumberedLuma(number);
    std::array<uint8_t, kWidth * kHeight / 2> uv;
    uv.fill(128);
    const content::AlloyCameraPlane planes[] = {{y, kWidth}, {uv, kWidth}};
    return view_ && content::WriteAlloyCameraFrame(
                        *view_, stream_, kFormat.frame, planes,
                        base::TimeTicks::Now(), gfx::ColorSpace::CreateREC709());
  }

  void NextFrame() {
    if (Send(next_) && ++next_ == 6) {
      timer_.Stop();
    }
  }

  base::WeakPtr<content::WebContents> view_;
  const std::string mode_;
  unsigned requests_ = 0;
  unsigned starts_ = 0;
  unsigned next_ = 1;
  uint64_t stream_ = 0;
  std::vector<CameraRequestOutcome> outcomes_;
  std::vector<CameraEndReason> endings_;
  base::RepeatingTimer timer_;
};

class CameraFixture final : public content::WebContentsUserData<CameraFixture> {
 public:
  const std::shared_ptr<NumberedCamera> provider;

 private:
  friend class content::WebContentsUserData<CameraFixture>;
  CameraFixture(content::WebContents* view,
                std::shared_ptr<NumberedCamera> camera)
      : WebContentsUserData(*view), provider(std::move(camera)) {}
  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

WEB_CONTENTS_USER_DATA_KEY_IMPL(CameraFixture);

content::WebContents* FindView(int id) {
  auto browser = CefBrowserHostBase::GetBrowserForBrowserId(id);
  return browser ? browser->GetWebContents() : nullptr;
}

}  // namespace

extern "C" CEF_EXPORT bool alloy_test_bind_numbered_camera(int browser_id,
                                                         const char* mode) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto* view = FindView(browser_id);
  if (!view || !mode || CameraFixture::FromWebContents(view)) {
    return false;
  }
  auto provider = std::make_shared<NumberedCamera>(*view, mode);
  if (!content::BindAlloyCamera(
          *view, provider, {{kDevice, "Alloy numbered camera", "", {kFormat}}})) {
    return false;
  }
  CameraFixture::CreateForWebContents(view, std::move(provider));
  return true;
}

extern "C" CEF_EXPORT bool alloy_test_control_numbered_camera(int browser_id,
                                                            const char* action) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto* view = FindView(browser_id);
  auto* fixture = view ? CameraFixture::FromWebContents(view) : nullptr;
  return fixture && action && fixture->provider->Control(action);
}
