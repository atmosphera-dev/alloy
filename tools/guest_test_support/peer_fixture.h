// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// The WebRTC loopback peer proof's capture provider (phase 2C; a test
// fixture, not a shipped helper). Public API only, the same in regular and
// guest views.
//
// Modes:
// - "av": microphone (numbered tones 1..8, 400 ms slots with 40 ms silence
//   before each 360 ms tone) and camera (8-bit binary vertical bar numbered
//   frames 1..225 at 25 fps, 320x180 NV12), stamped on one shared t0 clock.
// - "display": display video (8-bit binary vertical bar numbered frames
//   1..120 at 25 fps; 1..50 in 320x180 ARGB8888, 51..120 in 480x272 NV12).
#ifndef ALLOY_TOOLS_GUEST_TEST_SUPPORT_PEER_FIXTURE_H_
#define ALLOY_TOOLS_GUEST_TEST_SUPPORT_PEER_FIXTURE_H_

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include "capture_fixture.h"
#include "include/alloy/alloy_capture.h"

namespace alloy_fixture {

inline constexpr int kPeerVideoWidth = 320;
inline constexpr int kPeerVideoHeight = 180;
inline constexpr int kPeerDisplayLargeWidth = 480;
inline constexpr int kPeerDisplayLargeHeight = 272;
inline constexpr float kPeerVideoFps = 25.0f;
inline constexpr uint64_t kPeerFramePeriodUs = 40000;  // 25 fps.
inline constexpr int kPeerToneSlotPackets = 40;        // 400 ms.
inline constexpr int kPeerToneSilencePackets = 4;      // 40 ms before onset.
inline constexpr int kPeerAvFrames = 900;              // 36.0 s max at 25 fps.
inline constexpr int kPeerAvAudioPackets = 3600;       // 36.0 s max at 10 ms.
inline constexpr int kPeerDisplayFrames = 120;         // 4.8 s at 25 fps.
inline constexpr int kPeerDisplaySwitchFrame = 51;

// Ten vertical bars encode a 10-bit frame number 1..1023 (LSB on the left):
// luma 235 is 1, 16 is 0.
inline std::vector<uint8_t> NumberedLuma10(uint16_t number,
                                           int width,
                                           int height) {
  std::vector<uint8_t> bytes(width * height);
  for (int x = 0; x < width; ++x) {
    const int bit = std::min(9, x * 10 / width);
    bytes[x] = (number & (1u << bit)) ? 235 : 16;
  }
  for (int y = 1; y < height; ++y) {
    std::copy_n(bytes.begin(), width, bytes.begin() + y * width);
  }
  return bytes;
}

// Same 10 vertical bars in ARGB8888 (B, G, R, A in memory): white is 1.
inline std::vector<uint8_t> NumberedArgb10(uint16_t number,
                                           int width,
                                           int height) {
  std::vector<uint8_t> bytes(width * height * 4);
  for (int x = 0; x < width; ++x) {
    const int bit = std::min(9, x * 10 / width);
    const uint8_t v = (number & (1u << bit)) ? 255 : 0;
    const size_t at = static_cast<size_t>(x) * 4;
    bytes[at] = bytes[at + 1] = bytes[at + 2] = v;
    bytes[at + 3] = 255;
  }
  for (int y = 1; y < height; ++y) {
    std::copy_n(bytes.begin(), width * 4, bytes.begin() + y * width * 4);
  }
  return bytes;
}

inline bool SubmitNumbered10(AlloyCaptureVideoStream& stream,
                             uint16_t number,
                             int width,
                             int height,
                             alloy_capture_pixel_format_t format,
                             uint64_t capture_time_us) {
  auto frame = stream.AcquireFrame(width, height, format);
  if (!frame) {
    return false;
  }
  if (format == ALLOY_CAPTURE_PIXEL_FORMAT_ARGB8888) {
    const auto argb = NumberedArgb10(number, width, height);
    if (!frame->WritePlane(0, argb.data(), width * 4, width * 4, height)) {
      return false;
    }
  } else {
    const auto y = NumberedLuma10(number, width, height);
    const std::vector<uint8_t> uv(width * height / 2, 128);
    if (!frame->WritePlane(0, y.data(), width, width, height) ||
        !frame->WritePlane(1, uv.data(), width, width, height / 2)) {
      return false;
    }
  }
  frame->SetCaptureTimeUs(capture_time_us);
  return frame->Submit() == ALLOY_CAPTURE_WRITE_ACCEPTED;
}

// One 10 ms packet at index |packet| in the peer tone timeline: 40 ms silence
// then 360 ms of tone ((slot % 8) + 1) at 500..1200 Hz. Every 10 ms packet
// holds whole cycles of every tone frequency.
inline std::vector<float> PeerTonePacket(uint64_t packet) {
  std::vector<float> pcm(kPacketFrames, 0.0f);
  const int in_slot = static_cast<int>(packet % kPeerToneSlotPackets);
  if (in_slot < kPeerToneSilencePackets) {
    return pcm;
  }
  const int tone = static_cast<int>((packet / kPeerToneSlotPackets) % 8);
  const int hz = 500 + 100 * tone;
  for (int i = 0; i < kPacketFrames; ++i) {
    pcm[i] = 0.25f * static_cast<float>(
                         std::sin(2 * std::numbers::pi * hz * i / 48000.0));
  }
  return pcm;
}

class PeerCapture final : public AlloyCaptureProvider {
 public:
  explicit PeerCapture(std::string mode)
      : mode_(std::move(mode)), pacer_([this] { Pace(); }) {}

  ~PeerCapture() override {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    wake_.notify_all();
    pacer_.join();
  }

  bool Attach(CefRefPtr<AlloyCaptureBinding> binding) {
    std::lock_guard lock(mutex_);
    binding_ = binding;
    if (!binding) {
      return false;
    }
    if (mode_ == "av" || mode_ == "ungranted" || mode_ == "revoke") {
      auto mic = AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_MICROPHONE,
                                          "peer-mic", "Peer microphone", "");
      auto cam = AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_CAMERA,
                                          "peer-camera", "Peer camera", "");
      if (!mic || !mic->AddAudioFormat(48000, 1) || !cam ||
          !cam->AddVideoFormat(kPeerVideoWidth, kPeerVideoHeight, kPeerVideoFps,
                               ALLOY_CAPTURE_PIXEL_FORMAT_NV12) ||
          !binding->SetDevices(ALLOY_CAPTURE_KIND_MICROPHONE, {mic}) ||
          !binding->SetDevices(ALLOY_CAPTURE_KIND_CAMERA, {cam})) {
        return false;
      }
    }
    return true;
  }

  bool RevokeActiveDocument() {
    std::lock_guard lock(mutex_);
    if (!binding_ || !last_document_) {
      return false;
    }
    binding_->RevokeGrants(
        last_document_,
        ALLOY_CAPTURE_KIND_MICROPHONE | ALLOY_CAPTURE_KIND_CAMERA);
    Receipt("ALLOY_PEER_REVOKED " + std::to_string(last_document_));
    return true;
  }

  bool settled() {
    std::lock_guard lock(mutex_);
    return !mic_ && !camera_ && !display_;
  }

  bool faulted() {
    std::lock_guard lock(mutex_);
    return faulted_;
  }

  void OnCaptureRequest(CefRefPtr<AlloyCaptureRequest> request) override {
    std::lock_guard lock(mutex_);
    const uint32_t kinds = request->GetKindsMask();
    auto selection = AlloyCreateCaptureSelection();
    if (mode_ == "display") {
      if (!(kinds & ALLOY_CAPTURE_KIND_DISPLAY_VIDEO) ||
          !request->HasUserGesture() ||
          !selection->SelectDisplay("peer-screen", "Peer numbered screen",
                                    ALLOY_CAPTURE_DISPLAY_SURFACE_MONITOR,
                                    false) ||
          !request->Allow(selection)) {
        Fault("display request");
        request->Deny();
      }
      return;
    }
    const bool want_mic = (kinds & ALLOY_CAPTURE_KIND_MICROPHONE) != 0;
    const bool want_cam = (kinds & ALLOY_CAPTURE_KIND_CAMERA) != 0;
    if ((!want_mic && !want_cam) ||
        (want_mic &&
         !selection->SelectDevice(ALLOY_CAPTURE_KIND_MICROPHONE, "peer-mic")) ||
        (want_cam &&
         !selection->SelectDevice(ALLOY_CAPTURE_KIND_CAMERA, "peer-camera")) ||
        !request->Allow(selection)) {
      Fault("av request");
      request->Deny();
      return;
    }
    last_document_ = request->GetDocumentId();
  }

  void OnCaptureRequestEnded(uint64_t, alloy_capture_request_outcome_t,
                             alloy_capture_end_reason_t) override {}

  void OnAudioStreamStart(CefRefPtr<AlloyCaptureAudioStream> stream) override {
    std::lock_guard lock(mutex_);
    if ((mode_ != "av" && mode_ != "revoke") || mic_ ||
        stream->GetChannels() != 1 || !stream->Started(1, 16)) {
      Fault("audio start");
      stream->Fail(ALLOY_CAPTURE_START_ERROR);
      return;
    }
    mic_ = stream;
    Receipt("ALLOY_PEER_START audio " + std::to_string(stream->GetId()));
    wake_.notify_all();
  }

  void OnVideoStreamStart(CefRefPtr<AlloyCaptureVideoStream> stream) override {
    std::lock_guard lock(mutex_);
    if (stream->GetKind() == ALLOY_CAPTURE_KIND_CAMERA) {
      if ((mode_ != "av" && mode_ != "revoke") || camera_ ||
          !stream->Started(kPeerVideoWidth, kPeerVideoHeight, kPeerVideoFps,
                           ALLOY_CAPTURE_PIXEL_FORMAT_NV12, 4)) {
        Fault("camera start");
        stream->Fail(ALLOY_CAPTURE_START_ERROR);
        return;
      }
      camera_ = stream;
      Receipt("ALLOY_PEER_START camera " + std::to_string(stream->GetId()));
      wake_.notify_all();
      return;
    }
    if (mode_ != "display" || display_ ||
        !stream->Started(kPeerVideoWidth, kPeerVideoHeight, kPeerVideoFps,
                         ALLOY_CAPTURE_PIXEL_FORMAT_ARGB8888, 4)) {
      Fault("display start");
      stream->Fail(ALLOY_CAPTURE_START_ERROR);
      return;
    }
    display_ = stream;
    display_t0_ = NowUs();
    display_next_ = 1;
    Receipt("ALLOY_PEER_START display " + std::to_string(stream->GetId()));
    wake_.notify_all();
  }

  void OnRefreshRequested(uint64_t stream_id) override {
    std::lock_guard lock(mutex_);
    if (!display_ || display_->GetId() != stream_id) {
      return;
    }
    const int n = std::clamp(display_next_ - 1, 1, kPeerDisplayFrames);
    SendDisplayFrame(n, std::max(NowUs(), display_last_us_ + 1));
  }

  void OnStreamEnded(uint64_t id, alloy_capture_end_reason_t reason) override {
    std::lock_guard lock(mutex_);
    Receipt("ALLOY_PEER_END " + std::to_string(id) + ' ' +
            std::to_string(static_cast<int>(reason)));
    if (mic_ && mic_->GetId() == id) {
      mic_ = nullptr;
    }
    if (camera_ && camera_->GetId() == id) {
      camera_ = nullptr;
    }
    if (display_ && display_->GetId() == id) {
      display_ = nullptr;
    }
  }

  void OnUnbound(alloy_capture_end_reason_t reason) override {
    std::lock_guard lock(mutex_);
    Receipt("ALLOY_PEER_UNBOUND " + std::to_string(static_cast<int>(reason)));
    binding_ = nullptr;
  }

 private:
  void Fault(const std::string& what) {
    faulted_ = true;
    Receipt("ALLOY_CAPTURE_FIXTURE_FAULT peer " + what);
  }

  bool SendDisplayFrame(int number, uint64_t capture_time_us) {
    if (!display_) {
      return false;
    }
    const bool large = number >= kPeerDisplaySwitchFrame;
    const int w = large ? kPeerDisplayLargeWidth : kPeerVideoWidth;
    const int h = large ? kPeerDisplayLargeHeight : kPeerVideoHeight;
    const auto fmt = large ? ALLOY_CAPTURE_PIXEL_FORMAT_NV12
                           : ALLOY_CAPTURE_PIXEL_FORMAT_ARGB8888;
    const bool ok = SubmitNumbered10(*display_, static_cast<uint16_t>(number),
                                     w, h, fmt, capture_time_us);
    if (ok) {
      display_last_us_ = capture_time_us;
    }
    return ok;
  }

  void Pace() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
      const uint64_t now = NowUs();
      if (mode_ == "av" && mic_ && camera_) {
        if (!t0_ && now >= 10000) {
          const std::vector<float> silence(kPacketFrames, 0.0f);
          if (mic_->Write(silence.data(), kPacketFrames, now - 10000, 0) ==
              ALLOY_CAPTURE_WRITE_ACCEPTED) {
            t0_ = now - 10000;
            mic_next_ = 1;
            video_next_ = 1;
            Receipt("ALLOY_PEER_T0");
          }
        }
        while (t0_ && mic_ && mic_next_ < kPeerAvAudioPackets &&
               t0_ + static_cast<uint64_t>(mic_next_ + 1) * 10000 <= now) {
          const auto pcm = PeerTonePacket(mic_next_);
          const uint64_t pts = t0_ + static_cast<uint64_t>(mic_next_) * 10000;
          if (mic_->Write(pcm.data(), kPacketFrames, pts, 0) !=
              ALLOY_CAPTURE_WRITE_ACCEPTED) {
            ++mic_missed_;
          }
          ++mic_next_;
        }
        while (t0_ && camera_ && video_next_ <= kPeerAvFrames &&
               t0_ + static_cast<uint64_t>(video_next_) * kPeerFramePeriodUs <=
                   now) {
          const uint64_t pts =
              t0_ + static_cast<uint64_t>(video_next_) * kPeerFramePeriodUs;
          if (!SubmitNumbered10(*camera_, static_cast<uint16_t>(video_next_),
                                kPeerVideoWidth, kPeerVideoHeight,
                                ALLOY_CAPTURE_PIXEL_FORMAT_NV12, pts)) {
            ++video_missed_;
          }
          ++video_next_;
        }
      }
      if (mode_ == "display" && display_ && display_t0_) {
        while (display_next_ <= kPeerDisplayFrames &&
               display_t0_ +
                       static_cast<uint64_t>(display_next_) *
                           kPeerFramePeriodUs <=
                   now) {
          const uint64_t pts =
              display_t0_ +
              static_cast<uint64_t>(display_next_) * kPeerFramePeriodUs;
          if (!SendDisplayFrame(display_next_, pts)) {
            ++video_missed_;
          }
          ++display_next_;
        }
      }
      wake_.wait_for(lock, std::chrono::milliseconds(2));
    }
  }

  const std::string mode_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stopping_ = false;
  bool faulted_ = false;
  CefRefPtr<AlloyCaptureBinding> binding_;
  CefRefPtr<AlloyCaptureAudioStream> mic_;
  CefRefPtr<AlloyCaptureVideoStream> camera_;
  CefRefPtr<AlloyCaptureVideoStream> display_;
  uint64_t t0_ = 0;
  int mic_next_ = 0;
  int video_next_ = 0;
  uint64_t display_t0_ = 0;
  uint64_t display_last_us_ = 0;
  int display_next_ = 0;
  uint64_t mic_missed_ = 0;
  uint64_t video_missed_ = 0;
  uint64_t last_document_ = 0;
  std::thread pacer_;
  IMPLEMENT_REFCOUNTING(PeerCapture);
};

}  // namespace alloy_fixture

#endif  // ALLOY_TOOLS_GUEST_TEST_SUPPORT_PEER_FIXTURE_H_
