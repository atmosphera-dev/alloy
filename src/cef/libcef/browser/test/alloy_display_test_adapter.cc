// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <unistd.h>

#include <algorithm>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/no_destructor.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/task/sequenced_task_runner.h"
#include "base/functional/bind.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "brave/alloy/guest/capture/display_broker.h"
#include "brave/alloy/guest/capture/guest_capture_client.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "cef/include/internal/cef_export.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef_dll/cpptoc/alloy/alloy_guest_view_cpptoc.h"
#include "content/browser/alloy_display_capture.h"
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

// One receipt per write(2): provider callbacks and the probe's own output run
// on different threads, and a line written in pieces can interleave.
void Receipt(const std::string& line) {
  const std::string text = line + '\n';
  std::cout.flush();
  [[maybe_unused]] const auto written =
      ::write(STDOUT_FILENO, text.data(), text.size());
}

// Where the fixture's frames and stream controls go: the regular view's
// content ingress or a guest binding's app-side feed. Both address streams
// by stream ID only.
struct DisplayIngress {
  std::function<bool(uint64_t, VideoFrameFormat,
                     base::span<const GuestVideoPlane>, base::TimeTicks)>
      write;
  std::function<bool(uint64_t, bool)> mute;
  std::function<bool(uint64_t)> end;
  std::function<bool(uint64_t)> fail;
  std::function<AudioWriteResult(uint64_t, const float*, size_t,
                                 base::TimeTicks, uint32_t)>
      audio;
};

const DisplaySource kSource{"fixture-screen-1", "Alloy numbered screen",
                            DisplaySurface::kMonitor};
// Frames 1-3 are ARGB at the initial size; later frames are NV12 and larger.
constexpr VideoFrameFormat kSmall{320, 180, VideoPixelFormat::kArgb8888};
constexpr VideoFrameFormat kLarge{480, 272, VideoPixelFormat::kNv12};
constexpr auto kFramePeriod = base::Milliseconds(100);
// Display audio: interleaved stereo bursts longer than one 10 ms packet, so
// Alloy re-chunks them; levels 1-10 change every 2400 frames (five packets).
constexpr size_t kAudioBurstFrames = 1200;
constexpr size_t kAudioLevelFrames = 2400;
constexpr size_t kAudioFrames = 10 * kAudioLevelFrames;

// Four vertical bars encode the number in binary (white = 1).
std::vector<uint8_t> NumberedArgb(unsigned number, int width, int height) {
  std::vector<uint8_t> bytes(width * height * 4);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const uint8_t value = (number & (1u << (x / (width / 4)))) ? 255 : 0;
      const size_t at = (y * width + x) * 4;
      bytes[at] = bytes[at + 1] = bytes[at + 2] = value;
      bytes[at + 3] = 255;
    }
  }
  return bytes;
}

std::vector<uint8_t> NumberedLuma(unsigned number, int width, int height) {
  std::vector<uint8_t> bytes(width * height);
  for (int i = 0; i < width * height; ++i) {
    bytes[i] = (number & (1u << ((i % width) / (width / 4)))) ? 235 : 16;
  }
  return bytes;
}

class NumberedDisplay final : public DisplayProvider {
 public:
  explicit NumberedDisplay(std::string_view mode) : mode_(mode) {}

  void SetIngress(DisplayIngress ingress) { ingress_ = std::move(ingress); }

  void OnCaptureRequest(const DisplayRequestInfo& info,
                        std::shared_ptr<DisplayConsent> consent) override {
    ++requests_;
    gestures_ += info.user_gesture;
    Receipt("ALLOY_DISPLAY_REQUEST " + base::NumberToString(info.owner.request));
    if (mode_ == "consent-denied") {
      consent->Deny();
      return;
    }
    // Only the audio mode shares the source's audio; the others share
    // video alone, which getDisplayMedia allows.
    CHECK(consent->Allow({kSource, mode_ == "audio"}));
  }

  void OnCaptureRequestEnded(uint64_t id,
                             CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    outcomes_.push_back(outcome);
  }

  void OnVideoStreamStart(const DisplayStreamInfo& info,
                          scoped_refptr<VideoStreamStart> start) override {
    ++starts_;
    CHECK(!stream_);
    CHECK(info.source == kSource);
    Receipt("ALLOY_DISPLAY_START " + base::NumberToString(info.owner.generation));
    if (mode_ == "start-busy") {
      CHECK(start->Fail(CaptureStartFailure::kBusy));
      return;
    }
    stream_ = info.owner.generation;
    CHECK(start->Started({kSmall, 10}, 3));
  }

  void OnAudioStreamStart(const DisplayStreamInfo& info,
                          scoped_refptr<AudioStreamStart> start) override {
    CHECK(info.source == kSource);
    Receipt("ALLOY_DISPLAY_AUDIO_START " +
            base::NumberToString(info.owner.generation));
    audio_stream_ = info.owner.generation;
    ++audio_starts_;
    // Not the default capacity: the guest maps the ring at this size.
    CHECK(start->Started(2, 16));
  }

  void OnRefreshRequested(uint64_t id) override {
    CHECK(id == stream_);
    ++refreshes_;
    Receipt("ALLOY_DISPLAY_REFRESH " + base::NumberToString(id));
    // A static source: resubmit the current picture, under the number the
    // page is waiting for after it asked for a refresh.
    if (awaiting_refresh_) {
      awaiting_refresh_ = false;
      Send(7);
    }
  }

  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    Receipt(base::StrCat({"ALLOY_DISPLAY_END ", base::NumberToString(id), " ",
                          base::NumberToString(static_cast<int>(reason))}));
    timer_.Stop();
    if (id == stream_) {
      stream_ = 0;
    }
    if (id == audio_stream_) {
      audio_timer_.Stop();
      audio_stream_ = 0;
    }
    endings_.push_back(reason);
  }

  void OnUnbound() override {
    CHECK(!stream_ && !timer_.IsRunning() && !audio_stream_);
    Receipt("ALLOY_DISPLAY_UNBOUND");
    ingress_ = {};
  }

  bool Control(std::string_view action) {
    if (action == "VERIFY") {
      return Verify();
    }
    if (action == "SETTLED") {
      // Every stream has had its ending.
      return !stream_ && !audio_stream_;
    }
    if (!stream_ || !ingress_.write) {
      return false;
    }
    if (action == "START_FRAMES" && next_ == 1 && !timer_.IsRunning()) {
      timer_.Start(FROM_HERE, kFramePeriod, this, &NumberedDisplay::NextFrame);
      return true;
    }
    if (action == "AWAIT_REFRESH") {
      awaiting_refresh_ = true;
      return true;
    }
    if (action == "MUTE") {
      return ingress_.mute(stream_, true);
    }
    if (action == "SUBMIT_MUTED") {
      return Send(15);
    }
    if (action == "UNMUTE") {
      return ingress_.mute(stream_, false);
    }
    if (action == "SUBMIT_MUTED_UNMUTE") {
      return Send(15) && ingress_.mute(stream_, false);
    }
    if (action == "RESUME_FRAMES") {
      return Send(8);
    }
    if (action == "APP_END") {
      return ingress_.end(stream_);
    }
    if (action == "START_AUDIO" && audio_stream_ && !audio_timer_.IsRunning()) {
      audio_timer_.Start(FROM_HERE,
                         base::Seconds(1) * kAudioBurstFrames / 48000, this,
                         &NumberedDisplay::NextAudioBurst);
      return true;
    }
    return false;
  }

 private:
  bool Verify() const {
    using Outcome = CaptureRequestOutcome;
    if (mode_ == "no-activation") {
      return requests_ == 0 && starts_ == 0;
    }
    if (mode_ == "consent-denied") {
      return requests_ == 1 && starts_ == 0 &&
             outcomes_ == std::vector{Outcome::kDenied};
    }
    if (mode_ == "start-busy") {
      return requests_ == 1 && starts_ == 1 &&
             outcomes_ == std::vector{Outcome::kAdmitted} &&
             endings_ == std::vector{CaptureEndReason::kStartFailed};
    }
    const bool admitted = requests_ == 1 && gestures_ == 1 && starts_ == 1 &&
                          outcomes_ == std::vector{Outcome::kAdmitted};
    if (mode_ == "capture" || mode_ == "constraints") {
      // A guest page's stop may still be on its way; the runner checks the
      // printed ending receipt once the session is closed.
      return admitted && refreshes_ >= 1 &&
             (endings_.empty() ||
              endings_ == std::vector{CaptureEndReason::kTrackStopped});
    }
    if (mode_ == "audio") {
      // The page stops at the first level-10 packet, the 46th written.
      return admitted && audio_starts_ == 1 &&
             audio_frames_ >= 46 * kAudioPacketFrames;
    }
    if (mode_ == "app-end") {
      return admitted && endings_ == std::vector{CaptureEndReason::kRevoked};
    }
    return false;
  }

  bool Send(unsigned number) {
    const auto format = number <= 3 ? kSmall : kLarge;
    last_sent_ = std::max(base::TimeTicks::Now(), last_sent_);
    if (format.pixel_format == VideoPixelFormat::kArgb8888) {
      const auto argb = NumberedArgb(number, format.width, format.height);
      const GuestVideoPlane planes[] = {
          {argb, static_cast<size_t>(format.width) * 4}};
      return ingress_.write(stream_, format, planes, last_sent_);
    }
    const auto y = NumberedLuma(number, format.width, format.height);
    const std::vector<uint8_t> uv(format.width * format.height / 2, 128);
    const GuestVideoPlane planes[] = {
        {y, static_cast<size_t>(format.width)},
        {uv, static_cast<size_t>(format.width)}};
    return ingress_.write(stream_, format, planes, last_sent_);
  }

  // Numbers 1-10, 2400 frames each, as a constant level of 0.05 per number
  // on both channels, written as interleaved bursts. A burst that doesn't
  // fit is written again on the next tick.
  void NextAudioBurst() {
    std::vector<float> pcm;
    for (size_t frame = audio_frames_;
         frame < audio_frames_ + kAudioBurstFrames; ++frame) {
      const float level =
          0.05f * static_cast<float>(frame / kAudioLevelFrames + 1);
      pcm.insert(pcm.end(), {level, level});
    }
    if (ingress_.audio &&
        ingress_.audio(audio_stream_, pcm.data(), kAudioBurstFrames,
                       base::TimeTicks::Now(), 0) == AudioWriteResult::kAccepted &&
        (audio_frames_ += kAudioBurstFrames) == kAudioFrames) {
      audio_timer_.Stop();
    }
  }

  void NextFrame() {
    if (Send(next_) && ++next_ == 7) {
      timer_.Stop();
      // The source is static from now on. The next refresh request gets the
      // current picture, as frame 7. Guest pages can't be called back, so
      // arming doesn't wait for a page command.
      awaiting_refresh_ = true;
    }
  }

  DisplayIngress ingress_;
  const std::string mode_;
  unsigned requests_ = 0;
  unsigned gestures_ = 0;
  unsigned starts_ = 0;
  unsigned refreshes_ = 0;
  unsigned next_ = 1;
  bool awaiting_refresh_ = false;
  uint64_t stream_ = 0;
  uint64_t audio_stream_ = 0;
  size_t audio_frames_ = 0;
  unsigned audio_starts_ = 0;
  base::RepeatingTimer audio_timer_;
  std::vector<CaptureRequestOutcome> outcomes_;
  std::vector<CaptureEndReason> endings_;
  base::RepeatingTimer timer_;
  base::TimeTicks last_sent_;
};

class DisplayFixture final
    : public content::WebContentsUserData<DisplayFixture> {
 public:
  const std::shared_ptr<NumberedDisplay> provider;

 private:
  friend class content::WebContentsUserData<DisplayFixture>;
  DisplayFixture(content::WebContents* view,
                 std::shared_ptr<NumberedDisplay> display)
      : WebContentsUserData(*view), provider(std::move(display)) {}
  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

WEB_CONTENTS_USER_DATA_KEY_IMPL(DisplayFixture);

content::WebContents* FindView(int id) {
  auto browser = CefBrowserHostBase::GetBrowserForBrowserId(id);
  return browser ? browser->GetWebContents() : nullptr;
}

}  // namespace

// Verify only: bind the numbered display to this exact regular view.
extern "C" CEF_EXPORT bool alloy_test_bind_numbered_display(int browser_id,
                                                          const char* mode) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto* view = FindView(browser_id);
  if (!view || !mode || DisplayFixture::FromWebContents(view)) {
    return false;
  }
  auto provider = std::make_shared<NumberedDisplay>(mode);
  auto weak = view->GetWeakPtr();
  provider->SetIngress(
      {[weak](uint64_t stream, VideoFrameFormat format,
              base::span<const GuestVideoPlane> planes,
              base::TimeTicks captured) {
         std::vector<content::AlloyCameraPlane> content_planes;
         for (const auto& plane : planes) {
           content_planes.push_back({plane.bytes, plane.stride});
         }
         return weak && content::WriteAlloyDisplayFrame(
                            *weak, stream, format, content_planes, captured,
                            format.pixel_format == VideoPixelFormat::kNv12
                                ? gfx::ColorSpace::CreateREC709()
                                : gfx::ColorSpace::CreateSRGB());
       },
       [weak](uint64_t stream, bool muted) {
         return weak && content::SetAlloyDisplayMuted(*weak, stream, muted);
       },
       [weak](uint64_t stream) {
         return weak && content::EndAlloyDisplayStream(*weak, stream);
       },
       [weak](uint64_t stream) {
         return weak && content::FailAlloyDisplayStream(*weak, stream);
       },
       [weak](uint64_t stream, const float* pcm, size_t frames,
              base::TimeTicks time, uint32_t lost) {
         return weak ? content::WriteAlloyDisplayAudio(*weak, stream, pcm,
                                                       frames, time, lost)
                     : AudioWriteResult::kEnded;
       }});
  if (!content::BindAlloyDisplay(*view, provider)) {
    return false;
  }
  DisplayFixture::CreateForWebContents(view, std::move(provider));
  return true;
}

extern "C" CEF_EXPORT bool alloy_test_control_numbered_display(
    int browser_id,
    const char* action) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto* view = FindView(browser_id);
  auto* fixture = view ? DisplayFixture::FromWebContents(view) : nullptr;
  return fixture && action && fixture->provider->Control(action);
}

namespace {
// Guest fixtures, keyed by the native view unwrapped from the app's handle.
std::map<AlloyGuestView*, std::shared_ptr<NumberedDisplay>>& GuestDisplays() {
  static base::NoDestructor<
      std::map<AlloyGuestView*, std::shared_ptr<NumberedDisplay>>>
      displays;
  return *displays;
}
}  // namespace

// Verify only, on the app's CEF UI sequence: bind the numbered display to the
// exact guest view through the internal guest capture binding.
extern "C" CEF_EXPORT bool alloy_test_bind_guest_numbered_display(
    alloy_guest_view_999999_t* wrapped_view,
    const char* mode,
    void (*ready)(void*, bool),
    void* context) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto view = AlloyGuestViewCppToC_Unwrap(wrapped_view);
  if (!view || !mode || !ready || GuestDisplays().contains(view.get())) {
    return false;
  }
  auto provider = std::make_shared<NumberedDisplay>(mode);
  GuestDisplays()[view.get()] = provider;
  GuestCaptureProviders providers;
  providers.display = provider;
  return BindGuestViewCaptureForTest(
      view.get(), base::SequencedTaskRunner::GetCurrentDefault(),
      std::move(providers),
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
               },
               [feed](uint64_t stream) { return feed->EndStream(stream); },
               [feed](uint64_t stream) { return feed->FailStream(stream); },
               [feed](uint64_t stream, const float* pcm, size_t frames,
                      base::TimeTicks time, uint32_t lost) {
                 return feed->WriteAudio(stream, pcm, frames, time, lost);
               }});
        }
        ready(context, ok && feed);
      });
}

extern "C" CEF_EXPORT bool alloy_test_control_guest_numbered_display(
    alloy_guest_view_999999_t* wrapped_view,
    const char* action) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto view = AlloyGuestViewCppToC_Unwrap(wrapped_view);
  const auto found =
      view ? GuestDisplays().find(view.get()) : GuestDisplays().end();
  return found != GuestDisplays().end() && action &&
         found->second->Control(action);
}
