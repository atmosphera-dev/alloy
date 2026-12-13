// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <array>
#include <functional>
#include <map>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/no_destructor.h"
#include "base/task/sequenced_task_runner.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "brave/alloy/guest/capture/guest_capture_client.h"
#include "cef/include/internal/cef_export.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef_dll/cpptoc/alloy/alloy_guest_view_cpptoc.h"
#include "content/browser/alloy_camera_capture.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_user_data.h"
#include "ui/gfx/color_space.h"

// The generated wrapper defines this specialization in its .cc. The
// Verify adapter also instantiates its inline Unwrap outside that file.
template <>
CefWrapperType CefCppToCRefCounted<AlloyGuestView_999999_CppToC,
                                  AlloyGuestView,
                                  alloy_guest_view_999999_t>::kWrapperType;

namespace {

using namespace alloy::capture;

// Where the fixture's frames go: the regular view's content ingress or the
// guest binding's app-side feed. Both address streams by stream ID only.
struct CameraIngress {
  std::function<bool(uint64_t, VideoFrameFormat,
                     base::span<const GuestVideoPlane>, base::TimeTicks)>
      write;
  std::function<bool(uint64_t, bool)> mute;
};

constexpr char kDevice[] = "numbered-camera";
constexpr int kWidth = 160;
constexpr int kHeight = 96;
constexpr VideoStreamFormat kFormat{{kWidth, kHeight, VideoPixelFormat::kNv12}, 10};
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
  explicit NumberedCamera(std::string_view mode) : mode_(mode) {}

  void SetIngress(CameraIngress ingress) { ingress_ = std::move(ingress); }

  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> consent) override {
    ++requests_;
    if (mode_ == "consent-denied" || (mode_ == "stale" && requests_ > 1)) {
      consent->Deny();
    } else {
      CHECK(consent->Allow({"", kDevice}));
    }
  }

  void OnCaptureRequestEnded(uint64_t id,
                             CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    outcomes_.push_back(outcome);
  }

  void OnStreamStart(const CameraStreamInfo& info,
                     scoped_refptr<VideoStreamStart> start) override {
    ++starts_;
    CHECK(!stream_);
    CHECK(info.device == kDevice && info.requested_format == kFormat);
    stream_ = info.owner.generation;
    std::cout << "ALLOY_LIFETIME_CAMERA_START " << stream_ << std::endl;
    // The start answer is applied asynchronously. The page asks us to start
    // sending only after it has opened the track and installed its observer.
    start->Started(kFormat, 3);
  }

  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    CHECK(id == stream_);
    std::cout << "ALLOY_LIFETIME_CAMERA_END " << id << ' '
              << static_cast<int>(reason) << std::endl;
    timer_.Stop();
    resume_.Stop();
    stream_ = 0;
    endings_.push_back(reason);
  }

  void OnUnbound() override {
    CHECK(!stream_ && !timer_.IsRunning());
    std::cout << "ALLOY_LIFETIME_CAMERA_UNBOUND" << std::endl;
    ingress_ = {};
  }

  bool Control(std::string_view action) {
    if (action == "VERIFY") {
      return Verify();
    }
    if (action == "ENDED") {
      return endings_.size() == 1;
    }
    if (!stream_ || !ingress_.write) {
      return false;
    }
    if (action == "START_FRAMES" && next_ == 1 && !timer_.IsRunning()) {
      timer_.Start(FROM_HERE, kFramePeriod, this, &NumberedCamera::NextFrame);
      return true;
    }
    if (action == "MUTE" && next_ == 6) {
      return ingress_.mute(stream_, true);
    }
    if (action == "SUBMIT_MUTED") {
      return Send(15);
    }
    if (action == "UNMUTE") {
      return ingress_.mute(stream_, false);
    }
    // Guest pages can't be called back: submit while muted (dropped), then
    // unmute, in this order on the same ordered path.
    if (action == "SUBMIT_MUTED_UNMUTE") {
      return Send(15) && ingress_.mute(stream_, false);
    }
    if (action == "RESUME_FRAMES" && !resume_.IsRunning()) {
      // Pace like a real camera: Chromium drops frames that arrive faster
      // than the stream's frame rate.
      const auto due = last_sent_ + kFramePeriod - base::TimeTicks::Now();
      if (!due.is_positive()) {
        return Send(6);
      }
      resume_.Start(FROM_HERE, due, base::BindOnce(base::IgnoreResult(&NumberedCamera::Send),
                                                   base::Unretained(this), 6u));
      return true;
    }
    return false;
  }

 private:
  bool Verify() const {
    using Outcome = CaptureRequestOutcome;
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
             endings_ == std::vector{CaptureEndReason::kDocumentEnded};
    }
    return (mode_ == "capture" || mode_.starts_with("lifetime-")) &&
           requests_ == 1 && starts_ == 1 &&
           outcomes_ == std::vector{Outcome::kAdmitted};
  }

  bool Send(unsigned number) {
    const auto y = NumberedLuma(number);
    std::array<uint8_t, kWidth * kHeight / 2> uv;
    uv.fill(128);
    const GuestVideoPlane planes[] = {{y, kWidth}, {uv, kWidth}};
    last_sent_ = base::TimeTicks::Now();
    return ingress_.write &&
           ingress_.write(stream_, kFormat.frame, planes, last_sent_);
  }

  void NextFrame() {
    if (Send(next_) && ++next_ == 6) {
      timer_.Stop();
    }
  }

  CameraIngress ingress_;
  const std::string mode_;
  unsigned requests_ = 0;
  unsigned starts_ = 0;
  unsigned next_ = 1;
  uint64_t stream_ = 0;
  std::vector<CaptureRequestOutcome> outcomes_;
  std::vector<CaptureEndReason> endings_;
  base::RepeatingTimer timer_;
  base::OneShotTimer resume_;
  base::TimeTicks last_sent_;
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
  auto provider = std::make_shared<NumberedCamera>(mode);
  provider->SetIngress(
      {[view = view->GetWeakPtr()](uint64_t stream, VideoFrameFormat format,
                                   base::span<const GuestVideoPlane> planes,
                                   base::TimeTicks captured) {
         std::vector<content::AlloyCameraPlane> content_planes;
         for (const auto& plane : planes) {
           content_planes.push_back({plane.bytes, plane.stride});
         }
         return view && content::WriteAlloyCameraFrame(
                            *view, stream, format, content_planes, captured,
                            gfx::ColorSpace::CreateREC709());
       },
       [view = view->GetWeakPtr()](uint64_t stream, bool muted) {
         return view && content::SetAlloyCameraMuted(*view, stream, muted);
       }});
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

namespace {
// Guest fixtures, keyed by the native view unwrapped from the app's handle.
std::map<AlloyGuestView*, std::shared_ptr<NumberedCamera>>& GuestCameras() {
  static base::NoDestructor<std::map<AlloyGuestView*, std::shared_ptr<NumberedCamera>>>
      cameras;
  return *cameras;
}
}  // namespace

// Verify only, on the app's CEF UI sequence: bind the numbered camera to the
// exact guest view through the internal guest capture binding.
extern "C" CEF_EXPORT bool alloy_test_bind_guest_numbered_camera(
    alloy_guest_view_999999_t* wrapped_view,
    const char* mode,
    void (*ready)(void*, bool),
    void* context) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto view = AlloyGuestViewCppToC_Unwrap(wrapped_view);
  if (!view || !mode || !ready || GuestCameras().contains(view.get())) {
    return false;
  }
  auto provider = std::make_shared<NumberedCamera>(mode);
  GuestCameras()[view.get()] = provider;
  return BindGuestViewCaptureForTest(
      view.get(), base::SequencedTaskRunner::GetCurrentDefault(),
      {nullptr, {}, provider,
       {{kDevice, "Alloy numbered camera", "", {kFormat}}}},
      [provider, ready, context](bool ok, std::shared_ptr<GuestCaptureFeed> feed) {
        if (ok && feed) {
          provider->SetIngress(
              {[feed](uint64_t stream, VideoFrameFormat format,
                      base::span<const GuestVideoPlane> planes,
                      base::TimeTicks captured) {
                 return feed->WriteFrame(stream, format, planes, captured);
               },
               [feed](uint64_t stream, bool muted) {
                 return feed->SetMuted(stream, muted);
               }});
        }
        ready(context, ok && feed);
      });
}

extern "C" CEF_EXPORT bool alloy_test_control_guest_numbered_camera(
    alloy_guest_view_999999_t* wrapped_view,
    const char* action) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto view = AlloyGuestViewCppToC_Unwrap(wrapped_view);
  const auto found = view ? GuestCameras().find(view.get()) : GuestCameras().end();
  return found != GuestCameras().end() && action &&
         found->second->Control(action);
}
