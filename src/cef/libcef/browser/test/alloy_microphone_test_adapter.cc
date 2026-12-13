// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/check_op.h"
#include "base/no_destructor.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "brave/alloy/guest/capture/guest_capture_client.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "cef/include/internal/cef_export.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef_dll/cpptoc/alloy/alloy_guest_view_cpptoc.h"
#include "content/browser/alloy_microphone_capture.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/web_contents.h"

// The generated wrapper defines this specialization in its .cc. The
// Verify adapter also instantiates its inline Unwrap outside that file.
template <>
CefWrapperType CefCppToCRefCounted<AlloyGuestView_999999_CppToC,
                                  AlloyGuestView,
                                  alloy_guest_view_999999_t>::kWrapperType;

namespace {

using alloy::capture::AudioStreamStart;
using alloy::capture::AudioWriteResult;
using alloy::capture::CaptureEndReason;
using alloy::capture::CaptureRequestOutcome;
using alloy::capture::DeviceConsent;
using alloy::capture::DeviceRequestInfo;
using alloy::capture::MicrophoneStreamInfo;
using alloy::capture::kMicrophonePacketFrames;
using alloy::capture::kMicrophoneSampleRate;

// The app's interleaved PCM writer for one stream: the regular view's
// content ingress or a guest binding's app-side feed.
using Writer = std::function<AudioWriteResult(uint64_t, const float*, size_t,
                                              base::TimeTicks)>;

constexpr auto kPacketPeriod = base::Milliseconds(10);
constexpr int kPacketsPerTone = 24;
constexpr int kToneCount = 8;
constexpr char kDevice[] = "numbered-tone";

// Tone 1 is 500 Hz, tone 2 is 600 Hz, ..., tone 8 is 1200 Hz. Each
// packet has an integral number of periods so no phase carry is needed.
std::vector<float> MakeNumberedPacket(uint64_t number) {
  const int frequency = 500 + 100 * ((number / kPacketsPerTone) % kToneCount);
  std::vector<float> pcm(kMicrophonePacketFrames);
  for (size_t i = 0; i < pcm.size(); ++i) {
    pcm[i] = 0.25f * std::sin(2 * std::numbers::pi * frequency * i /
                              kMicrophoneSampleRate);
  }
  return pcm;
}

// Writes one numbered 10 ms packet per period from Started on. Writes the
// page can't take yet are FULL and don't advance the numbering.
class ToneStream {
 public:
  ToneStream(uint64_t id, Writer writer) : id_(id), writer_(std::move(writer)) {
    timer_.Start(FROM_HERE, kPacketPeriod, this, &ToneStream::Send);
  }

  uint64_t id() const { return id_; }

 private:
  void Send() {
    const auto pcm = MakeNumberedPacket(next_);
    if (writer_(id_, pcm.data(), pcm.size(),
                base::TimeTicks::Now() - kPacketPeriod) ==
        AudioWriteResult::kAccepted) {
      ++next_;
    }
  }

  const uint64_t id_;
  const Writer writer_;
  uint64_t next_ = 0;
  base::RepeatingTimer timer_;
};

class NumberedToneProvider final : public alloy::capture::MicrophoneProvider {
 public:
  explicit NumberedToneProvider(bool allow, bool regular = false)
      : allow_(allow), regular_(regular) {}

  void SetWriter(Writer writer) { writer_ = std::move(writer); }

  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> consent) override {
    if (allow_) {
      // A request that also asks for a camera gets the first one offered.
      CHECK(consent->Allow(
          {kDevice, info.cameras.empty() ? std::string() : info.cameras.front()}));
    } else {
      consent->Deny();
    }
  }

  void OnCaptureRequestEnded(uint64_t, CaptureRequestOutcome,
                             CaptureEndReason) override {}

  void OnAudioStreamStart(const MicrophoneStreamInfo& info,
                          scoped_refptr<AudioStreamStart> start) override {
    CHECK_EQ(info.device, kDevice);
    if (!writer_ || !start->Started(info.channels, 8)) {
      start->Fail(alloy::capture::CaptureStartFailure::kError);
      return;
    }
    streams_.emplace_back(info.owner.generation, writer_);
    if (regular_) {
      std::cout << "ALLOY_LIFETIME_MIC_START " << info.owner.generation
                << std::endl;
    }
  }

  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    const auto erased = std::erase_if(
        streams_, [id](const ToneStream& stream) { return stream.id() == id; });
    if (erased && regular_) {
      ++ends_;
      std::cout << "ALLOY_LIFETIME_MIC_END " << id << ' '
                << static_cast<int>(reason) << std::endl;
    }
  }

  void OnUnbound() override { streams_.clear(); }

  int ends() const { return ends_; }

 private:
  const bool allow_;
  const bool regular_;
  Writer writer_;
  int ends_ = 0;
  std::list<ToneStream> streams_;
};

// The regular-view provider of each bound browser, for end receipts.
std::map<int, std::weak_ptr<NumberedToneProvider>>& RegularProviders() {
  static base::NoDestructor<std::map<int, std::weak_ptr<NumberedToneProvider>>>
      providers;
  return *providers;
}

}  // namespace

// Private Verify-only entry point, resolved by the native fixture on CEF UI.
extern "C" CEF_EXPORT bool alloy_test_bind_numbered_microphone(int browser_id,
                                                             bool allow) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto browser = CefBrowserHostBase::GetBrowserForBrowserId(browser_id);
  auto* view = browser ? browser->GetWebContents() : nullptr;
  if (!view) {
    return false;
  }
  auto broker = content::GetOrCreateAlloyMicrophoneBroker(*view);
  if (!broker) {
    return false;
  }
  auto provider = std::make_shared<NumberedToneProvider>(allow, true);
  provider->SetWriter([weak = view->GetWeakPtr()](
                          uint64_t stream, const float* pcm, size_t frames,
                          base::TimeTicks time) {
    return weak ? content::WriteAlloyMicrophoneAudio(*weak, stream, pcm, frames,
                                                     time, 0)
                : AudioWriteResult::kEnded;
  });
  RegularProviders()[browser_id] = provider;
  const auto binding = broker->Bind(std::move(provider));
  return broker->SetCatalog(binding, {{kDevice, "Alloy numbered tones", 1}});
}

// Started streams the regular-view provider has ended, or -1 if unbound.
extern "C" CEF_EXPORT int alloy_test_numbered_microphone_ends(int browser_id) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const auto found = RegularProviders().find(browser_id);
  const auto provider =
      found == RegularProviders().end() ? nullptr : found->second.lock();
  return provider ? provider->ends() : -1;
}

// As above, resolved by the Verify fixture on the app's CEF UI sequence.
// The fixture passes a transit reference from AlloyGuestViewCToCpp_Unwrap.
// Resolve the original native object, not an ID (which is session-local).
extern "C" CEF_EXPORT bool alloy_test_bind_guest_numbered_microphone(
    alloy_guest_view_999999_t* wrapped_view,
    bool allow,
    void (*ready)(void*, bool),
    void* context) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto view = AlloyGuestViewCppToC_Unwrap(wrapped_view);
  auto provider = std::make_shared<NumberedToneProvider>(allow);
  return ready && alloy::capture::BindGuestViewCaptureForTest(
      view.get(), base::SequencedTaskRunner::GetCurrentDefault(),
      {provider, {{kDevice, "Alloy numbered tones", 1}}, nullptr, {}},
      [provider, ready, context](
          bool ok, std::shared_ptr<alloy::capture::GuestCaptureFeed> feed) {
        if (ok && feed) {
          provider->SetWriter([feed](uint64_t stream, const float* pcm,
                                     size_t frames, base::TimeTicks time) {
            return feed->WriteAudio(stream, pcm, frames, time, 0);
          });
        }
        ready(context, ok && feed);
      });
}
