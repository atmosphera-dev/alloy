// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <list>
#include <map>
#include <memory>
#include <numbers>
#include <string>
#include <utility>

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

// The generated wrapper defines this specialization in its .cc. The
// Verify adapter also instantiates its inline Unwrap outside that file.
template <>
CefWrapperType CefCppToCRefCounted<AlloyGuestView_999999_CppToC,
                                  AlloyGuestView,
                                  alloy_guest_view_999999_t>::kWrapperType;

namespace {

using alloy::capture::MicrophonePacket;
using alloy::capture::CaptureStopReason;
using alloy::capture::MicrophoneIngressAccounting;
using alloy::capture::MicrophoneSamples;
using alloy::capture::kMicrophonePacketFrames;
using alloy::capture::kMicrophoneSampleRate;
using alloy::guest::Owner;

constexpr auto kPacketPeriod = base::Milliseconds(10);
constexpr int kPacketsPerTone = 24;
constexpr int kToneCount = 8;
constexpr char kDevice[] = "numbered-tone";

// Tone 1 is 500 Hz, tone 2 is 600 Hz, ..., tone 8 is 1200 Hz. Each
// packet has an integral number of periods so no phase carry is needed.
MicrophonePacket MakeNumberedPacket(uint64_t number) {
  const int frequency = 500 + 100 * ((number / kPacketsPerTone) % kToneCount);
  MicrophonePacket packet;
  packet.first_sample = base::TimeTicks::Now() - kPacketPeriod;
  packet.planar_pcm.resize(kMicrophonePacketFrames);
  for (size_t i = 0; i < packet.planar_pcm.size(); ++i) {
    packet.planar_pcm[i] =
        0.25f * std::sin(2 * std::numbers::pi * frequency * i /
                         kMicrophoneSampleRate);
  }
  return packet;
}

class ToneStream {
 public:
  ToneStream(Owner owner, MicrophoneSamples samples)
      : owner_(owner), samples_(std::move(samples)) {
    timer_.Start(FROM_HERE, kPacketPeriod, this, &ToneStream::Send);
  }

  bool Owns(const Owner& owner) const { return owner_ == owner; }

 private:
  void Send() {
    // Stop may retire this stream synchronously while delivering a packet.
    auto samples = samples_;
    samples.Run(MakeNumberedPacket(next_++));
  }

  const Owner owner_;
  const MicrophoneSamples samples_;
  uint64_t next_ = 0;
  base::RepeatingTimer timer_;
};

class NumberedToneProvider final : public alloy::capture::MicrophoneProvider {
 public:
  explicit NumberedToneProvider(bool allow, bool regular = false)
      : allow_(allow), regular_(regular) {}

  void RequestConsent(Owner owner,
                      std::string origin,
                      std::string device,
                      base::OnceCallback<void(bool)> reply) override {
    std::move(reply).Run(allow_ && device == kDevice);
  }

  void Start(Owner owner, std::string device, MicrophoneSamples samples) override {
    CHECK_EQ(device, kDevice);
    streams_.emplace_back(owner, std::move(samples));
    if (regular_) {
      std::cout << "ALLOY_LIFETIME_MIC_START " << owner.generation << std::endl;
    }
  }

  void Stop(Owner owner) override {
    std::erase_if(streams_, [&owner](const ToneStream& stream) {
      return stream.Owns(owner);
    });
  }

  void Retire(Owner owner, bool started, bool,
              MicrophoneIngressAccounting, CaptureStopReason reason) override {
    if (!started) {
      return;
    }
    Stop(owner);
    if (regular_) {
      ++ends_;
      std::cout << "ALLOY_LIFETIME_MIC_END " << owner.generation << ' '
                << static_cast<int>(reason) << std::endl;
    }
  }

  int ends() const { return ends_; }

 private:
  const bool allow_;
  const bool regular_;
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
  return ready && alloy::capture::BindGuestViewCaptureForTest(
      view.get(), base::SequencedTaskRunner::GetCurrentDefault(),
      {std::make_shared<NumberedToneProvider>(allow),
       {{kDevice, "Alloy numbered tones", 1}}, nullptr, {}},
      [ready, context](bool ok, std::shared_ptr<alloy::capture::GuestCaptureFeed>) {
        ready(context, ok);
      });
}
