// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// The echo proof's capture provider (phase 2C; a test fixture, not a
// shipped helper). Public API only, the same in regular and guest views. It
// plays a known far end into the playout reference and writes the
// microphone as the far end D later, 6 dB down, plus a near-end 1 kHz tone,
// all with exact timestamps on the one clock. echo_probe.html measures what
// echo cancellation left. The page's analysis regenerates the same signals
// (EchoFarEnd and the timeline below are mirrored there).
#ifndef ALLOY_TOOLS_GUEST_TEST_SUPPORT_ECHO_FIXTURE_H_
#define ALLOY_TOOLS_GUEST_TEST_SUPPORT_ECHO_FIXTURE_H_

#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include "capture_fixture.h"
#include "include/alloy/alloy_capture.h"

namespace alloy_fixture {

// The timeline, in 48 kHz samples from T0 (the first microphone packet the
// page took): silence, a 3 kHz near-end sync burst, then segment 1 (far end
// only), segment 2 (near end only) and segment 3 (both). The event cases
// play the far end only, from segment 1 to the end, and act at kEchoEvent.
inline constexpr int64_t kEchoSyncStart = 24000;   // 0.5 s
inline constexpr int64_t kEchoSyncEnd = 28800;     // 0.6 s
inline constexpr int64_t kEchoFarStart = 48000;    // 1 s
inline constexpr int64_t kEchoNearStart = 240000;  // 5 s
inline constexpr int64_t kEchoBothStart = 336000;  // 7 s
inline constexpr int64_t kEchoEnd = 432000;        // 9 s
inline constexpr int64_t kEchoEvent = kEchoNearStart;
// The microphone keeps going (silence) until the page stops reading.
inline constexpr int64_t kEchoWriteEnd = 528000;  // 11 s
// Whether the timeline is written. The reference outlives an ended stream and
// always runs to the end. Without one the microphone counts: the page's stop
// ends its stream at once, which may only cut the silence after the signals.
constexpr bool EchoTimelineWritten(bool reference, bool streaming,
                                   int64_t samples) {
  return samples >= kEchoWriteEnd ||
         (!reference && !streaming && samples >= kEchoEnd);
}
static_assert(EchoTimelineWritten(true, false, kEchoWriteEnd));
static_assert(EchoTimelineWritten(false, true, kEchoWriteEnd));
static_assert(EchoTimelineWritten(false, false, kEchoEnd));
static_assert(!EchoTimelineWritten(false, false, kEchoEnd - 1));
static_assert(!EchoTimelineWritten(false, true, kEchoWriteEnd - 1));
static_assert(!EchoTimelineWritten(true, false, kEchoWriteEnd - 1));

// The reference is written this far ahead of when it is heard.
inline constexpr uint64_t kEchoReferenceLeadUs = 30000;

// The far end: xorshift32 noise (seed 0x1234567) through a 4 kHz one-pole
// low-pass and a 200 Hz one-pole high-pass, scaled to about 0.15 RMS.
inline std::vector<double> EchoFarEnd(size_t samples) {
  std::vector<double> out(samples);
  uint32_t state = 0x1234567;
  const double low = 1 - std::exp(-2 * std::numbers::pi * 4000 / 48000.0);
  const double high = std::exp(-2 * std::numbers::pi * 200 / 48000.0);
  double lp = 0, hp = 0, previous = 0;
  for (size_t n = 0; n < samples; ++n) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    const double white = state / 4294967296.0 * 2 - 1;
    lp += low * (white - lp);
    hp = high * (hp + lp - previous);
    previous = lp;
    out[n] = 0.45 * hp;
  }
  return out;
}

struct EchoOptions {
  int delay_ms = 40;
  // "app": the far end; "silence": zeros; "none": no reference is set.
  std::string reference = "app";
  // "": the three segments; "reset": the delay becomes |reset_delay_ms| and
  // Reset() is called; "null": SetPlayoutReference(null); "unbind":
  // Unbind(); "close": |close_view| (the probe closes the view).
  std::string event;
  int reset_delay_ms = 150;
  std::function<void()> close_view;
};

class EchoCapture final : public AlloyCaptureProvider {
 public:
  explicit EchoCapture(EchoOptions options)
      : options_(std::move(options)),
        far_(EchoFarEnd(kEchoWriteEnd)),
        pacer_([this] { Pace(); }) {}

  ~EchoCapture() override {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    wake_.notify_all();
    pacer_.join();
  }

  // The timeline is written and ALLOY_ECHO_WRITES printed.
  bool reported() {
    std::lock_guard lock(mutex_);
    return reported_;
  }

  bool Attach(CefRefPtr<AlloyCaptureBinding> binding) {
    std::lock_guard lock(mutex_);
    binding_ = binding;
    if (!binding) {
      return false;
    }
    auto device = AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_MICROPHONE,
                                           "echo-mic", "Echo microphone", "");
    if (!device || !device->AddAudioFormat(48000, 1) ||
        !binding->SetDevices(ALLOY_CAPTURE_KIND_MICROPHONE, {device})) {
      return false;
    }
    if (options_.reference != "none") {
      reference_ = AlloyCreatePlayoutReference(48000, 1);
      if (!reference_) {
        return false;
      }
      binding->SetPlayoutReference(reference_);
    }
    return true;
  }

  void OnCaptureRequest(CefRefPtr<AlloyCaptureRequest> request) override {
    auto selection = AlloyCreateCaptureSelection();
    if (request->GetKindsMask() != ALLOY_CAPTURE_KIND_MICROPHONE ||
        !selection->SelectDevice(ALLOY_CAPTURE_KIND_MICROPHONE, "echo-mic") ||
        !request->Allow(selection)) {
      Fault("request");
      request->Deny();
    }
  }
  void OnCaptureRequestEnded(uint64_t, alloy_capture_request_outcome_t,
                             alloy_capture_end_reason_t) override {}
  void OnAudioStreamStart(CefRefPtr<AlloyCaptureAudioStream> stream) override {
    std::lock_guard lock(mutex_);
    if (stream_ || stream->GetChannels() != 1 || !stream->Started(1, 16)) {
      Fault("start");
      stream->Fail(ALLOY_CAPTURE_START_ERROR);
      return;
    }
    stream_ = stream;
  }
  void OnVideoStreamStart(CefRefPtr<AlloyCaptureVideoStream> stream) override {
    Fault("video start");
    stream->Fail(ALLOY_CAPTURE_START_NOT_FOUND);
  }
  void OnRefreshRequested(uint64_t) override {}
  void OnStreamEnded(uint64_t id, alloy_capture_end_reason_t reason) override {
    std::lock_guard lock(mutex_);
    Receipt("ALLOY_ECHO_END " + std::to_string(id) + ' ' +
            std::to_string(static_cast<int>(reason)));
    stream_ = nullptr;
  }
  void OnUnbound(alloy_capture_end_reason_t reason) override {
    std::lock_guard lock(mutex_);
    Receipt("ALLOY_ECHO_UNBOUND " + std::to_string(static_cast<int>(reason)));
    binding_ = nullptr;
  }

 private:
  void Fault(const std::string& what) {
    Receipt("ALLOY_CAPTURE_FIXTURE_FAULT echo " + what);
  }

  bool FarOn(int64_t n) const {
    if (n < kEchoFarStart || n >= kEchoEnd) {
      return false;
    }
    return !options_.event.empty() || n < kEchoNearStart || n >= kEchoBothStart;
  }
  double Played(int64_t n) const { return n >= 0 && FarOn(n) ? far_[n] : 0; }
  double Near(int64_t n) const {
    return options_.event.empty() && n >= kEchoNearStart && n < kEchoEnd
               ? 0.1 * std::sin(2 * std::numbers::pi * 1000 * n / 48000.0)
               : 0;
  }
  double Sync(int64_t n) const {
    return n >= kEchoSyncStart && n < kEchoSyncEnd
               ? 0.2 * std::sin(2 * std::numbers::pi * 3000 *
                                (n - kEchoSyncStart) / 48000.0)
               : 0;
  }
  int64_t DelaySamples(int64_t n) const {
    const int ms = options_.event == "reset" && n >= kEchoEvent
                       ? options_.reset_delay_ms
                       : options_.delay_ms;
    return 48 * ms;
  }
  std::vector<float> MicPacket(int64_t first) const {
    std::vector<float> pcm(kPacketFrames);
    for (int i = 0; i < kPacketFrames; ++i) {
      const int64_t n = first + i;
      pcm[i] = static_cast<float>(0.5 * Played(n - DelaySamples(n)) + Near(n) +
                                  Sync(n));
    }
    return pcm;
  }
  std::vector<float> ReferencePacket(int64_t first) const {
    std::vector<float> pcm(kPacketFrames);
    if (options_.reference == "app") {
      for (int i = 0; i < kPacketFrames; ++i) {
        pcm[i] = static_cast<float>(Played(first + i));
      }
    }
    return pcm;
  }

  // The event, on the pacer thread, just before the reference reaches it.
  void Event() {
    Receipt("ALLOY_ECHO_EVENT " + options_.event);
    if (options_.event == "reset") {
      reference_->Reset();
    } else if (options_.event == "null" && binding_) {
      binding_->SetPlayoutReference(nullptr);
    } else if (options_.event == "unbind" && binding_) {
      binding_->Unbind();
    } else if (options_.event == "close" && options_.close_view) {
      options_.close_view();
    }
    after_event_ = true;
  }

  // Every 2 ms: microphone packets once captured, reference packets
  // kEchoReferenceLeadUs before they are heard.
  void Pace() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
      const uint64_t now = NowUs();
      if (stream_ && !t0_ && now >= 10000) {
        // Until the page records, writes are FULL; the timeline starts at the
        // first packet it takes (silence).
        const std::vector<float> silence(kPacketFrames);
        if (stream_->Write(silence.data(), kPacketFrames, now - 10000, 0) ==
            ALLOY_CAPTURE_WRITE_ACCEPTED) {
          t0_ = now - 10000;
          mic_next_ = 1;
          Receipt("ALLOY_ECHO_T0");
        }
      }
      while (t0_ && stream_ && mic_next_ * kPacketFrames < kEchoWriteEnd &&
             t0_ + (mic_next_ + 1) * 10000 <= now) {
        const auto pcm = MicPacket(mic_next_ * kPacketFrames);
        if (stream_->Write(pcm.data(), kPacketFrames, t0_ + mic_next_ * 10000,
                           0) != ALLOY_CAPTURE_WRITE_ACCEPTED) {
          ++mic_missed_;
        }
        ++mic_next_;
      }
      while (t0_ && reference_ && ref_next_ * kPacketFrames < kEchoWriteEnd &&
             t0_ + ref_next_ * 10000 <= now + kEchoReferenceLeadUs) {
        if (!options_.event.empty() && !after_event_ &&
            ref_next_ * kPacketFrames >= kEchoEvent) {
          Event();
        }
        const auto pcm = ReferencePacket(ref_next_ * kPacketFrames);
        const auto result = reference_->Write(pcm.data(), kPacketFrames,
                                              t0_ + ref_next_ * 10000, 0);
        ++(after_event_ ? after_[result] : before_[result]);
        ++ref_next_;
      }
      if (t0_ && !reported_ &&
          EchoTimelineWritten(
              !!reference_, !!stream_,
              (reference_ ? ref_next_ : mic_next_) * kPacketFrames)) {
        reported_ = true;
        Report();
      }
      wake_.wait_for(lock, std::chrono::milliseconds(2));
    }
  }

  void Report() {
    const auto counts = [](const std::map<int, int>& results) {
      std::string text;
      for (int r : {ALLOY_CAPTURE_WRITE_ACCEPTED, ALLOY_CAPTURE_WRITE_FULL,
                    ALLOY_CAPTURE_WRITE_INVALID, ALLOY_CAPTURE_WRITE_ENDED}) {
        const auto found = results.find(r);
        text += ' ' + std::to_string(found == results.end() ? 0 : found->second);
      }
      return text;
    };
    Receipt("ALLOY_ECHO_WRITES mic_missed " + std::to_string(mic_missed_) +
            " ref_before" + counts(before_) + " ref_after" + counts(after_));
  }

  const EchoOptions options_;
  const std::vector<double> far_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stopping_ = false;
  CefRefPtr<AlloyCaptureBinding> binding_;
  CefRefPtr<AlloyPlayoutReference> reference_;
  CefRefPtr<AlloyCaptureAudioStream> stream_;
  uint64_t t0_ = 0;
  int64_t mic_next_ = 0;
  int64_t ref_next_ = 0;
  uint64_t mic_missed_ = 0;
  bool after_event_ = false;
  bool reported_ = false;
  // Reference write results (alloy_capture_write_result_t) before and after
  // the event.
  std::map<int, int> before_, after_;
  // Last: the pacing thread starts once every member above exists.
  std::thread pacer_;
  IMPLEMENT_REFCOUNTING(EchoCapture);
};

}  // namespace alloy_fixture

#endif  // ALLOY_TOOLS_GUEST_TEST_SUPPORT_ECHO_FIXTURE_H_
