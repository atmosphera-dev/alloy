// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// The integration probes' reference capture provider (a test fixture, not a
// shipped helper). It uses only the public capture API
// (include/alloy/alloy_capture.h), the same way in regular and guest views:
// numbered microphone tones, numbered camera frames, numbered display frames
// that change size and format, and numbered display audio. Its frames and
// packets are paced on its own thread; provider callbacks arrive on the
// binding's sequence and the probe's controls on the probe's thread.
#ifndef ALLOY_TOOLS_GUEST_TEST_SUPPORT_CAPTURE_FIXTURE_H_
#define ALLOY_TOOLS_GUEST_TEST_SUPPORT_CAPTURE_FIXTURE_H_

#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "include/alloy/alloy_capture.h"

namespace alloy_fixture {

// The probes' one stdout path. Provider callbacks run on the binding's
// thread and the probe's own events on others; every line is written whole,
// in one write(2), under one process-wide lock, so lines never interleave.
inline void WriteLine(const std::string& line) {
  static std::mutex output;
  const std::string text = line + '\n';
  std::lock_guard lock(output);
  [[maybe_unused]] const auto written =
      ::write(STDOUT_FILENO, text.data(), text.size());
}

inline void Receipt(const std::string& line) {
  WriteLine(line);
}

// CLOCK_MONOTONIC microseconds, the capture API's clock.
inline uint64_t NowUs() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return static_cast<uint64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
}

inline constexpr char kMicrophone[] = "numbered-tone";
inline constexpr char kSecondMicrophone[] = "numbered-tone-2";
inline constexpr char kCamera[] = "numbered-camera";
inline constexpr char kSecondCamera[] = "numbered-camera-2";
inline constexpr char kScreen[] = "fixture-screen-1";
inline constexpr int kCameraWidth = 160;
inline constexpr int kCameraHeight = 96;
// The second camera format of the RECONFIGURE cases.
inline constexpr int kLargeCameraWidth = 320;
inline constexpr int kLargeCameraHeight = 192;
inline constexpr float kCameraRate = 10;
inline constexpr int kPacketFrames = 480;  // 10 ms at 48 kHz.

// Tone 1 is 500 Hz, ..., tone 8 is 1200 Hz, 24 packets each; every packet
// holds whole periods, so no phase is carried.
inline std::vector<float> NumberedTonePacket(uint64_t number) {
  const int frequency = 500 + 100 * ((number / 24) % 8);
  std::vector<float> pcm(kPacketFrames);
  for (size_t i = 0; i < pcm.size(); ++i) {
    pcm[i] = 0.25f * std::sin(2 * std::numbers::pi * frequency * i / 48000);
  }
  return pcm;
}

// Four vertical bars encode a number in binary: luma 235 is 1, 16 is 0.
inline std::vector<uint8_t> NumberedLuma(unsigned number, int width, int height) {
  std::vector<uint8_t> bytes(width * height);
  for (int i = 0; i < width * height; ++i) {
    bytes[i] = (number & (1u << ((i % width) / (width / 4)))) ? 235 : 16;
  }
  return bytes;
}

// The same bars in ARGB8888 (B, G, R, A in memory): white is 1.
inline std::vector<uint8_t> NumberedArgb(unsigned number, int width, int height) {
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

// Copies one numbered frame into a slot of |stream| and submits it.
inline bool SubmitNumbered(AlloyCaptureVideoStream& stream,
                           unsigned number,
                           int width,
                           int height,
                           alloy_capture_pixel_format_t format,
                           uint64_t capture_time_us) {
  auto frame = stream.AcquireFrame(width, height, format);
  if (!frame) {
    return false;
  }
  if (format == ALLOY_CAPTURE_PIXEL_FORMAT_ARGB8888) {
    const auto argb = NumberedArgb(number, width, height);
    if (!frame->WritePlane(0, argb.data(), width * 4, width * 4, height)) {
      return false;
    }
  } else {
    const auto y = NumberedLuma(number, width, height);
    const std::vector<uint8_t> uv(width * height / 2, 128);
    if (!frame->WritePlane(0, y.data(), width, width, height) ||
        !frame->WritePlane(1, uv.data(), width, width, height / 2)) {
      return false;
    }
  }
  frame->SetCaptureTimeUs(capture_time_us);
  return frame->Submit() == ALLOY_CAPTURE_WRITE_ACCEPTED;
}

// What one probe exercises. A kind left unset isn't in the catalog and isn't
// expected to be asked for.
struct Options {
  // The microphone: allowed or denied; |microphone_receipts| prints the
  // regular views' lifetime receipts.
  std::optional<bool> microphone_allow;
  bool microphone_receipts = false;
  std::optional<std::string> camera_mode;
  std::optional<std::string> display_mode;
  // Runs once OnUnbound has returned, off the fixture's lock: the probe binds
  // the view again there (the "unbind" camera mode, Clarification 8).
  std::function<void()> after_unbound;
};

// Camera modes for the v3 contract cases (capture_contract.mjs), which may
// hold several camera streams at once.
inline bool IsCameraContract(const std::string& mode) {
  return mode == "unbind" || mode == "rebound" || mode == "app-end" ||
         mode == "revoke";
}

// The same contract cases for the microphone, run by the camera probes.
inline bool IsMicrophoneContract(const std::string& mode) {
  return mode == "mic-unbind" || mode == "mic-rebound" ||
         mode == "mic-app-end" || mode == "mic-revoke";
}

// Combined microphone and camera requests (Note (4), Clarifications 6-7).
inline bool IsCombined(const std::string& mode) {
  return mode.starts_with("combined");
}

// The provider's start answer for the start cases (v3 section 4, row 2;
// Clarifications 1 and 4): "start-<reason>" fails the camera's start,
// "mic-start-<reason>" the microphone's; nullopt for any other mode.
inline std::optional<alloy_capture_start_failure_t> StartFailure(
    std::string_view mode) {
  mode.remove_prefix(mode.starts_with("mic-") ? 4 : 0);
  if (mode == "start-busy") return ALLOY_CAPTURE_START_BUSY;
  if (mode == "start-not-found") return ALLOY_CAPTURE_START_NOT_FOUND;
  if (mode == "start-not-allowed") return ALLOY_CAPTURE_START_NOT_ALLOWED;
  if (mode == "start-error") return ALLOY_CAPTURE_START_ERROR;
  return std::nullopt;
}

// applyConstraints to the camera's other format (v3 section 4, row 9): the
// stream ends RECONFIGURE and a new one starts; "reconfigure-abort" holds
// the new start, which the page then abandons (Clarification 2).
inline bool IsReconfigure(std::string_view mode) {
  return mode == "reconfigure" || mode == "reconfigure-abort";
}

// The cases about one kind's stream: start answers, the producer's write
// results (v3 section 4, rows 3-5) and device removal (section 2, row 4).
inline bool IsStartCase(const std::string& mode) {
  const std::string_view rest =
      std::string_view(mode).substr(mode.starts_with("mic-") ? 4 : 0);
  return StartFailure(mode) || rest == "started-retry" || rest == "writes" ||
         rest == "removal" || mode == "mic-mute" || mode == "pick-other" ||
         IsReconfigure(mode);
}

// The fixture options for a camera probe mode: the microphone and combined
// cases also publish and allow the microphone, with its receipts.
inline Options CameraProbeOptions(const std::string& mode) {
  Options options{.camera_mode = mode};
  if (mode.starts_with("mic-") || IsCombined(mode)) {
    options.microphone_allow = true;
    options.microphone_receipts = true;
  }
  return options;
}

// The mode of the binding a probe makes once the first one is unbound
// (Clarification 8), or empty when the mode doesn't bind again.
inline std::string ReboundMode(const std::string& mode) {
  if (mode == "unbind") {
    return "rebound";
  }
  return mode == "mic-unbind" ? "mic-rebound" : "";
}

class NumberedCapture final : public AlloyCaptureProvider {
 public:
  explicit NumberedCapture(Options options)
      : options_(std::move(options)), pacer_([this] { Pace(); }) {}

  ~NumberedCapture() override {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    wake_.notify_all();
    pacer_.join();
  }

  // Publishes the catalogs of the probe's kinds on |binding|.
  bool Attach(CefRefPtr<AlloyCaptureBinding> binding) {
    std::lock_guard lock(mutex_);
    binding_ = binding;
    bool ok = !!binding;
    if (ok && options_.microphone_allow) {
      ok = Publish(ALLOY_CAPTURE_KIND_MICROPHONE);
    }
    if (ok && options_.camera_mode) {
      ok = Publish(ALLOY_CAPTURE_KIND_CAMERA);
    }
    return ok;
  }

  // The camera catalog: |first| is the default; "pick-other" adds a second
  // camera with the same format, which the app picks instead (decision (f)).
  std::vector<CefRefPtr<AlloyCaptureDevice>> CameraCatalog(
      CefRefPtr<AlloyCaptureDevice> first) const {
    if (options_.camera_mode != "pick-other") {
      return {first};
    }
    auto second = AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_CAMERA, kSecondCamera,
                                           "Alloy numbered camera 2", "");
    second->AddVideoFormat(kCameraWidth, kCameraHeight, kCameraRate,
                           ALLOY_CAPTURE_PIXEL_FORMAT_NV12);
    return {first, second};
  }

  // Publishes the probe's catalog of |kind| on the binding.
  bool Publish(alloy_capture_kind_t kind) {
    bool ok = !!binding_;
    if (ok && kind == ALLOY_CAPTURE_KIND_MICROPHONE) {
      auto mic = AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_MICROPHONE, kMicrophone,
                                          "Alloy numbered tones", "");
      std::vector<CefRefPtr<AlloyCaptureDevice>> mics{mic};
      if (options_.camera_mode == "combined-exact") {
        // An exact request for the first may not be answered with this one.
        mics.push_back(AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_MICROPHONE,
                                                kSecondMicrophone,
                                                "Alloy numbered tones 2", ""));
      }
      ok = std::ranges::all_of(mics, [](const auto& device) {
             return device && device->AddAudioFormat(48000, 1);
           }) &&
           binding_->SetDevices(ALLOY_CAPTURE_KIND_MICROPHONE, mics);
    }
    if (ok && kind == ALLOY_CAPTURE_KIND_CAMERA) {
      auto camera = AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_CAMERA, kCamera,
                                             "Alloy numbered camera", "");
      ok = camera &&
           camera->AddVideoFormat(kCameraWidth, kCameraHeight, kCameraRate,
                                  ALLOY_CAPTURE_PIXEL_FORMAT_NV12) &&
           (!IsReconfigure(*options_.camera_mode) ||
            camera->AddVideoFormat(kLargeCameraWidth, kLargeCameraHeight, kCameraRate,
                                   ALLOY_CAPTURE_PIXEL_FORMAT_NV12)) &&
           binding_->SetDevices(ALLOY_CAPTURE_KIND_CAMERA, CameraCatalog(camera));
    }
    return ok;
  }

  CefRefPtr<AlloyCaptureBinding> binding() {
    std::lock_guard lock(mutex_);
    return binding_;
  }

  // AlloyCaptureProvider, on the binding's sequence.
  void OnCaptureRequest(CefRefPtr<AlloyCaptureRequest> request) override {
    std::lock_guard lock(mutex_);
    const uint32_t kinds = request->GetKindsMask();
    request_kinds_[request->GetId()] = kinds;
    if (kinds & ALLOY_CAPTURE_KIND_DISPLAY_VIDEO) {
      if (!options_.display_mode) {
        request->Deny();  // This probe doesn't share a screen.
        return;
      }
      ++display_requests_;
      display_gestures_ += request->HasUserGesture();
      Receipt("ALLOY_DISPLAY_REQUEST " + std::to_string(request->GetId()));
      const std::string& mode = display_mode();
      if (mode == "consent-denied") {
        request->Deny();
        return;
      }
      // Only the audio modes share the source's audio; the others share
      // video alone, which getDisplayMedia allows.
      auto selection = AlloyCreateCaptureSelection();
      if (!selection->SelectDisplay(kScreen, "Alloy numbered screen",
                                    ALLOY_CAPTURE_DISPLAY_SURFACE_MONITOR,
                                    mode == "audio" || mode == "audio-start-busy") ||
          !request->Allow(selection)) {
        Fault("display Allow");
        request->Deny();
      }
      return;
    }
    camera_requests_ += !!(kinds & ALLOY_CAPTURE_KIND_CAMERA);
    microphone_requests_ += !!(kinds & ALLOY_CAPTURE_KIND_MICROPHONE);
    generations_.push_back(request->GetCatalogGeneration());
    device_requests_.push_back(
        {kinds, request->IsExact(), RequestedIds(*request, ALLOY_CAPTURE_KIND_MICROPHONE)});
    if (hold_answers_) {
      held_.push_back(request);  // Answered by HoldAnswers(false).
      return;
    }
    AnswerDeviceRequest(request, /*late=*/false);
  }

  void OnCaptureRequestEnded(uint64_t request_id,
                             alloy_capture_request_outcome_t outcome,
                             alloy_capture_end_reason_t) override {
    std::lock_guard lock(mutex_);
    ended_requests_.push_back(request_id);
    const uint32_t kinds = request_kinds_[request_id];
    if (kinds & ALLOY_CAPTURE_KIND_CAMERA) {
      camera_outcomes_.push_back(outcome);
    }
    if (kinds & ALLOY_CAPTURE_KIND_MICROPHONE) {
      microphone_outcomes_.push_back(outcome);
    }
    if (kinds & ALLOY_CAPTURE_KIND_DISPLAY_VIDEO) {
      display_outcomes_.push_back(outcome);
    }
  }

  // While held, microphone and camera requests wait for the app's answer
  // (a prompt the user hasn't answered); releasing answers them now. A
  // request that ended meanwhile must refuse the late answer.
  void HoldAnswers(bool hold) {
    std::lock_guard lock(mutex_);
    hold_answers_ = hold;
    if (hold) {
      return;
    }
    for (auto& request : std::exchange(held_, {})) {
      const bool ended = std::ranges::find(ended_requests_, request->GetId()) !=
                         ended_requests_.end();
      AnswerDeviceRequest(request, ended);
    }
  }

 private:
  // The probe's rule for a microphone and/or camera request. A late answer
  // (the request already ended) must be refused by Alloy.
  void AnswerDeviceRequest(CefRefPtr<AlloyCaptureRequest> request, bool late) {
    const uint32_t kinds = request->GetKindsMask();
    const bool microphone = kinds & ALLOY_CAPTURE_KIND_MICROPHONE;
    const bool camera = kinds & ALLOY_CAPTURE_KIND_CAMERA;
    const std::string camera_mode = options_.camera_mode.value_or("");
    const bool deny =
        (microphone && !options_.microphone_allow.value_or(false)) ||
        (camera && (!options_.camera_mode || camera_mode == "consent-denied" ||
                    (camera_mode == "stale" && camera_requests_ > 1)));
    if (deny) {
      request->Deny();
      return;
    }
    if (microphone && camera && request->IsExact() &&
        options_.camera_mode == "combined-exact") {
      // Clarification 7: the exact microphone may not be swapped for another,
      // and a refused Allow doesn't consume the request.
      auto other = AlloyCreateCaptureSelection();
      exact_swap_refused_ =
          other->SelectDevice(ALLOY_CAPTURE_KIND_MICROPHONE, kSecondMicrophone) &&
          other->SelectDevice(ALLOY_CAPTURE_KIND_CAMERA, kCamera) &&
          !request->Allow(other);
    }
    auto selection = AlloyCreateCaptureSelection();
    const bool selected =
        (!microphone ||
         selection->SelectDevice(ALLOY_CAPTURE_KIND_MICROPHONE, kMicrophone)) &&
        (!camera || selection->SelectDevice(
                        ALLOY_CAPTURE_KIND_CAMERA,
                        options_.camera_mode == "pick-other" ? kSecondCamera : kCamera));
    const bool allowed = selected && request->Allow(selection);
    if (late) {
      Receipt(std::string("ALLOY_LATE_ANSWER ") + std::to_string(request->GetId()) +
              (allowed ? " allowed" : " refused"));
      if (allowed) {
        Fault("late Allow accepted");
      }
      return;
    }
    if (!allowed) {
      Fault("device Allow");
      request->Deny();
    }
  }

 public:

  void OnAudioStreamStart(CefRefPtr<AlloyCaptureAudioStream> stream) override {
    std::lock_guard lock(mutex_);
    if (stream->GetKind() == ALLOY_CAPTURE_KIND_DISPLAY_AUDIO) {
      Receipt("ALLOY_DISPLAY_AUDIO_START " + std::to_string(stream->GetId()));
      ++display_audio_starts_;
      display_audio_ = stream;
      if (display_mode() == "audio-start-busy") {
        // Clarification 5: the audio start fails before the page has its
        // streams.
        if (!stream->Fail(ALLOY_CAPTURE_START_BUSY)) {
          Fault("display audio Fail");
        }
        return;
      }
      // Not the default capacity: the guest maps the ring at this size.
      if (stream->GetSourceId().ToString() != kScreen || !stream->Started(2, 16)) {
        Fault("display audio start");
      }
      return;
    }
    ++microphone_starts_;
    if (options_.microphone_receipts) {
      Receipt("ALLOY_LIFETIME_MIC_START " + std::to_string(stream->GetId()));
    }
    const std::string& mode = options_.camera_mode.value_or("");
    if (mode.starts_with("mic-") && StartFailure(mode)) {
      failed_microphones_.push_back(stream->GetId());
      if (!stream->Fail(*StartFailure(mode))) {
        Fault("microphone Fail");
      }
      return;
    }
    if (mode == "mic-started-retry") {
      // Clarifications 1 and 4: an out-of-range capacity and another channel
      // count are refused, and the start stays pending.
      const int other = stream->GetChannels() == 1 ? 2 : 1;
      retry_refusals_ = !stream->Started(stream->GetChannels(), 65) +
                        !stream->Started(other, 8);
    }
    if (stream->GetSourceId().ToString() != kMicrophone ||
        !stream->Started(stream->GetChannels(), 8)) {
      Fault("microphone start");
      stream->Fail(ALLOY_CAPTURE_START_ERROR);
      return;
    }
    if (mode == "mic-writes") {
      writes_ok_ = CheckAudioWrites(*stream);
    }
    tones_.push_back({stream, 0, 0});
  }

  // v3 section 4, row 3, before the pacer's first write: malformed writes
  // are INVALID, a write larger than the ring is FULL (and still advances
  // the time), and the stream continues.
  static bool CheckAudioWrites(AlloyCaptureAudioStream& stream) {
    const uint64_t at = NowUs() - 50000;  // Before the pacer's first write.
    const auto packet = NumberedTonePacket(0);
    std::vector<float> large(8193, 0.25f);
    std::vector<float> broken(kPacketFrames, std::nanf(""));
    const std::vector results{
        stream.Write(nullptr, kPacketFrames, at, 0),
        stream.Write(packet.data(), 0, at, 0),
        stream.Write(large.data(), 8193, at, 0),
        stream.Write(broken.data(), kPacketFrames, at, 0),
        stream.Write(large.data(), 8192, at, 0),
        stream.Write(packet.data(), kPacketFrames, at, 0)};
    std::string receipt = "ALLOY_MIC_WRITES";
    for (const auto result : results) {
      receipt += ' ' + std::to_string(static_cast<int>(result));
    }
    Receipt(receipt);
    return results == std::vector{ALLOY_CAPTURE_WRITE_INVALID, ALLOY_CAPTURE_WRITE_INVALID,
                                  ALLOY_CAPTURE_WRITE_INVALID, ALLOY_CAPTURE_WRITE_INVALID,
                                  ALLOY_CAPTURE_WRITE_FULL, ALLOY_CAPTURE_WRITE_INVALID};
  }

  void OnVideoStreamStart(CefRefPtr<AlloyCaptureVideoStream> stream) override {
    std::lock_guard lock(mutex_);
    if (stream->GetKind() == ALLOY_CAPTURE_KIND_CAMERA) {
      ++camera_starts_;
      const bool large = IsReconfigure(*options_.camera_mode) &&
                         stream->GetWidth() == kLargeCameraWidth &&
                         stream->GetHeight() == kLargeCameraHeight;
      if ((camera_ && !IsCameraContract(*options_.camera_mode) &&
           !IsCombined(*options_.camera_mode) &&
           !IsReconfigure(*options_.camera_mode)) ||
          stream->GetSourceId().ToString() !=
              (*options_.camera_mode == "pick-other" ? kSecondCamera : kCamera) ||
          (!large && (stream->GetWidth() != kCameraWidth ||
                      stream->GetHeight() != kCameraHeight)) ||
          stream->GetPixelFormat() != ALLOY_CAPTURE_PIXEL_FORMAT_NV12) {
        Fault("camera start");
      }
      cameras_[stream->GetId()] = stream;
      Receipt("ALLOY_LIFETIME_CAMERA_START " + std::to_string(stream->GetId()));
      const std::string& mode = *options_.camera_mode;
      const auto failure = mode == "combined-start-fail"
                               ? std::optional(ALLOY_CAPTURE_START_BUSY)
                               : mode.starts_with("mic-") ? std::nullopt
                                                          : StartFailure(mode);
      if (failure) {
        if (!stream->Fail(*failure)) {
          Fault("camera Fail");
        }
        return;
      }
      if (mode == "started-retry") {
        // Clarifications 1 and 4: an out-of-range capacity and a format other
        // than the requested one are refused; the start stays pending.
        retry_refusals_ =
            !stream->Started(kCameraWidth, kCameraHeight, kCameraRate,
                             ALLOY_CAPTURE_PIXEL_FORMAT_NV12, 9) +
            !stream->Started(kCameraWidth, kCameraHeight, kCameraRate,
                             ALLOY_CAPTURE_PIXEL_FORMAT_YUY2, 3);
      }
      if (large && mode == "reconfigure-abort") {
        return;  // Held: the page abandons it (Clarification 2).
      }
      camera_ = stream;  // The latest camera stream gets the frames.
      camera_width_ = stream->GetWidth();
      camera_height_ = stream->GetHeight();
      // The page asks for frames only after it opened the track.
      if (!stream->Started(camera_width_, camera_height_, kCameraRate,
                           ALLOY_CAPTURE_PIXEL_FORMAT_NV12, 3)) {
        Fault("camera Started");
      }
      return;
    }
    ++display_starts_;
    if (display_ || stream->GetSourceId().ToString() != kScreen) {
      Fault("display start");
    }
    Receipt("ALLOY_DISPLAY_START " + std::to_string(stream->GetId()));
    if (display_mode() == "start-busy") {
      if (!stream->Fail(ALLOY_CAPTURE_START_BUSY)) {
        Fault("display Fail");
      }
      return;
    }
    display_ = stream;
    if (!stream->Started(320, 180, 10, ALLOY_CAPTURE_PIXEL_FORMAT_ARGB8888, 3)) {
      Fault("display Started");
    }
  }

  void OnRefreshRequested(uint64_t stream_id) override {
    std::lock_guard lock(mutex_);
    if (!display_ || display_->GetId() != stream_id) {
      Fault("refresh");
      return;
    }
    ++refreshes_;
    Receipt("ALLOY_DISPLAY_REFRESH " + std::to_string(stream_id));
    // A static source resubmits its current picture, under the number the
    // page waits for after it asked for a refresh.
    if (std::exchange(awaiting_refresh_, false)) {
      SendDisplay(7);
    }
  }

  void OnStreamEnded(uint64_t stream_id,
                     alloy_capture_end_reason_t reason) override {
    std::lock_guard lock(mutex_);
    const std::string ending =
        std::to_string(stream_id) + ' ' + std::to_string(static_cast<int>(reason));
    if (auto tone = std::ranges::find_if(tones_, [&](const Tone& tone) {
          return tone.stream->GetId() == stream_id;
        });
        tone != tones_.end()) {
      // The producer sees ENDED by the time the provider learns the ending.
      const auto pcm = NumberedTonePacket(0);
      microphone_refused_after_end_ =
          tone->stream->Write(pcm.data(), pcm.size(), NowUs(), 0) ==
          ALLOY_CAPTURE_WRITE_ENDED;
      tones_.erase(tone);
      MicrophoneEnded(stream_id, reason);
      return;
    }
    if (std::erase(failed_microphones_, stream_id)) {
      MicrophoneEnded(stream_id, reason);
      return;
    }
    if (auto ended = cameras_.find(stream_id); ended != cameras_.end()) {
      Receipt("ALLOY_LIFETIME_CAMERA_END " + ending);
      // v3 section 1, row 6: the producer sees ENDED by the time the
      // provider learns the ending.
      camera_refused_after_end_ =
          ended->second->IsEnded() &&
          !ended->second->AcquireFrame(kCameraWidth, kCameraHeight,
                                       ALLOY_CAPTURE_PIXEL_FORMAT_NV12);
      ending_order_.push_back("end");
      if (camera_ == ended->second) {
        camera_ = nullptr;
        camera_frames_ = false;
        camera_resume_ = false;
      }
      cameras_.erase(ended);
      camera_endings_.push_back(reason);
      return;
    }
    Receipt("ALLOY_DISPLAY_END " + ending);
    display_frames_ = false;
    if (display_ && display_->GetId() == stream_id) {
      display_ = nullptr;
    }
    if (display_audio_ && display_audio_->GetId() == stream_id) {
      display_audio_ = nullptr;
      display_audio_running_ = false;
    }
    display_endings_.push_back(reason);
  }

  void OnUnbound(alloy_capture_end_reason_t reason) override {
    std::unique_lock lock(mutex_);
    if (!tones_.empty() || !cameras_.empty() || display_ || display_audio_) {
      Fault("unbound with a live stream");
    }
    unbound_reason_ = reason;
    if (options_.camera_mode) {
      Receipt("ALLOY_LIFETIME_CAMERA_UNBOUND");
      ending_order_.push_back("unbound");
      if (IsLiveCameraEnding()) {
        Receipt(std::string("ALLOY_CAMERA_ENDING_VERIFY ") +
                (VerifyCameraEnding(reason) ? "ok" : "failed"));
      }
      if (options_.camera_mode == "unbind") {
        Receipt(std::string("ALLOY_CAPTURE_UNBIND_VERIFY ") +
                (VerifyUnbind(reason) ? "ok" : "failed"));
      }
      if (options_.camera_mode == "mic-unbind") {
        Receipt(std::string("ALLOY_CAPTURE_UNBIND_VERIFY ") +
                (VerifyMicrophoneUnbind(reason) ? "ok" : "failed"));
      }
    }
    if (options_.display_mode) {
      Receipt("ALLOY_DISPLAY_UNBOUND");
    }
    binding_ = nullptr;
    lock.unlock();
    if (options_.after_unbound) {
      options_.after_unbound();
    }
  }

  // A microphone stream of this provider ended (started or failed).
  void MicrophoneEnded(uint64_t stream_id, alloy_capture_end_reason_t reason) {
    microphone_endings_.push_back(reason);
    if (IsMicrophoneContract(options_.camera_mode.value_or(""))) {
      ending_order_.push_back("end");
    }
    if (options_.microphone_receipts) {
      ++microphone_ends_;
      Receipt("ALLOY_LIFETIME_MIC_END " + std::to_string(stream_id) + ' ' +
              std::to_string(static_cast<int>(reason)));
    }
  }

  // The probe's controls, from any thread. False when the action doesn't
  // apply now.
  bool Control(std::string_view action) {
    std::lock_guard lock(mutex_);
    if (options_.display_mode) {
      return DisplayControl(action);
    }
    return CameraControl(action);
  }

  // Microphone streams this provider started and saw end (regular views).
  int microphone_ends() {
    std::lock_guard lock(mutex_);
    return microphone_ends_;
  }
  std::optional<alloy_capture_end_reason_t> unbound_reason() {
    std::lock_guard lock(mutex_);
    return unbound_reason_;
  }
  bool faulted() {
    std::lock_guard lock(mutex_);
    return faulted_;
  }

 private:
  struct Tone {
    CefRefPtr<AlloyCaptureAudioStream> stream;
    uint64_t next;
    uint64_t due_us;
  };

  // A microphone and/or camera request as the app saw it.
  struct DeviceRequest {
    uint32_t kinds;
    bool exact;
    std::vector<std::string> microphone_ids;
    bool operator==(const DeviceRequest&) const = default;
  };

  static std::vector<std::string> RequestedIds(AlloyCaptureRequest& request,
                                               alloy_capture_kind_t kind) {
    std::vector<CefString> ids;
    request.GetRequestedDeviceIds(kind, ids);
    return {ids.begin(), ids.end()};
  }

  const std::string& display_mode() const {
    static const std::string none;
    return options_.display_mode ? *options_.display_mode : none;
  }

  void Fault(const std::string& what) {
    faulted_ = true;
    Receipt("ALLOY_CAPTURE_FIXTURE_FAULT " + what);
  }

  bool CameraControl(std::string_view action) {
    const std::string& mode = *options_.camera_mode;
    if (IsMicrophoneContract(mode)) {
      return MicrophoneControl(action);
    }
    if (action == "VERIFY") {
      return IsStartCase(mode)  ? VerifyStart()
             : IsCombined(mode) ? VerifyCombined()
                                : VerifyCamera();
    }
    if (action == "REMOVE" && binding_) {
      // The app's device goes away: its streams end DEVICE_REMOVED.
      return binding_->SetDevices(RemovalKind(), {});
    }
    if (action == "RESTORE") {
      return Publish(RemovalKind());
    }
    if (mode == "mic-mute" && !tones_.empty() &&
        (action == "MUTE" || action == "UNMUTE")) {
      // Clarification 3 for the microphone: the page's onmute and onunmute
      // follow at once, without a restart.
      return Mute(*tones_.back().stream, action == "MUTE");
    }
    if (action == "REVOKE_ALL" && binding_ && camera_) {
      binding_->RevokeGrants(camera_->GetDocumentId(),
                             ALLOY_CAPTURE_KIND_MICROPHONE | ALLOY_CAPTURE_KIND_CAMERA);
      return true;
    }
    if (action == "ENDED") {
      return camera_endings_.size() == 1;
    }
    if (action == "UNBIND" && binding_) {
      binding_->Unbind();
      return true;
    }
    if (!camera_) {
      return false;
    }
    if (action == "END" && !camera_->IsEnded()) {
      camera_->End();
      return true;
    }
    if (action == "REVOKE" && binding_) {
      binding_->RevokeGrants(camera_->GetDocumentId(), ALLOY_CAPTURE_KIND_CAMERA);
      return true;
    }
    if (action == "START_FRAMES" && camera_next_ == 1 && !camera_frames_) {
      if (mode == "writes") {
        writes_ok_ = CheckVideoWrites(*camera_);
      }
      camera_frames_ = true;
      camera_due_us_ = NowUs() + 100000;
      wake_.notify_all();
      return true;
    }
    if (action == "MUTE" && camera_next_ == 6) {
      return Mute(*camera_, true);
    }
    if (action == "SUBMIT_MUTED") {
      return SendCamera(15);
    }
    if (action == "UNMUTE") {
      return Mute(*camera_, false);
    }
    // Guest pages can't be called back: submit while muted (dropped), then
    // unmute, in this order.
    if (action == "SUBMIT_MUTED_UNMUTE") {
      return SendCamera(15) && Mute(*camera_, false);
    }
    if (action == "RESUME_FRAMES" && !camera_resume_) {
      // Pace like a real camera: Chromium drops frames that arrive faster
      // than the stream's frame rate.
      camera_resume_ = true;
      camera_resume_us_ = camera_last_us_ + 100000;
      wake_.notify_all();
      return true;
    }
    return false;
  }

  bool VerifyCamera() const {
    const std::string& mode = *options_.camera_mode;
    const auto admitted = std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED};
    if (faulted_) {
      return false;
    }
    if (mode == "unsupported-format" || mode == "mixed") {
      return camera_requests_ == 0 && camera_starts_ == 0 &&
             camera_outcomes_.empty();
    }
    if (mode == "consent-denied") {
      return camera_requests_ == 1 && camera_starts_ == 0 &&
             camera_outcomes_ == std::vector{ALLOY_CAPTURE_REQUEST_DENIED};
    }
    if (mode == "stale") {
      return camera_requests_ == 2 && camera_starts_ == 1 && !camera_ &&
             camera_outcomes_ == std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED,
                                             ALLOY_CAPTURE_REQUEST_DENIED} &&
             camera_endings_ == std::vector{ALLOY_CAPTURE_END_DOCUMENT_ENDED};
    }
    if (mode == "app-end") {
      // End() ended the first stream REVOKED and dropped the grant: the
      // page's next getUserMedia asked again.
      return camera_requests_ == 2 && camera_starts_ == 2 &&
             camera_outcomes_ == std::vector(2, ALLOY_CAPTURE_REQUEST_ADMITTED) &&
             !camera_endings_.empty() &&
             camera_endings_[0] == ALLOY_CAPTURE_END_REVOKED;
    }
    if (mode == "revoke") {
      // The second stream reused the grant (no request); RevokeGrants ended
      // both REVOKED; the third asked again.
      return camera_requests_ == 2 && camera_starts_ == 3 &&
             camera_outcomes_ == std::vector(2, ALLOY_CAPTURE_REQUEST_ADMITTED) &&
             camera_endings_.size() >= 2 &&
             camera_endings_[0] == ALLOY_CAPTURE_END_REVOKED &&
             camera_endings_[1] == ALLOY_CAPTURE_END_REVOKED;
    }
    if (IsLiveCameraEnding()) {
      // The page has frames 1-5 and keeps the track; the view goes next.
      return camera_requests_ == 1 && camera_starts_ == 1 &&
             camera_outcomes_ == admitted && camera_ && !camera_->IsEnded() &&
             camera_accepted_ >= 5 && camera_endings_.empty();
    }
    return (mode == "capture" || mode == "rebound" || mode.starts_with("lifetime-")) &&
           camera_requests_ == 1 && camera_starts_ == 1 &&
           camera_outcomes_ == admitted;
  }

  // The view of a live camera closes ("close") or its guest is lost
  // ("disconnect"), Note (7).
  bool IsLiveCameraEnding() const {
    return options_.camera_mode == "close" ||
           options_.camera_mode == "disconnect";
  }

  // Note (7): the stream ends once with the view's reason, before the
  // binding's OnUnbound with the same reason; the ended stream refuses
  // frames, and no frame is accepted after the end.
  bool VerifyCameraEnding(alloy_capture_end_reason_t unbound) const {
    const auto expected = options_.camera_mode == "close"
                              ? ALLOY_CAPTURE_END_VIEW_CLOSED
                              : ALLOY_CAPTURE_END_DISCONNECTED;
    return !faulted_ && camera_requests_ == 1 && camera_starts_ == 1 &&
           camera_outcomes_ ==
               std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED} &&
           camera_endings_ == std::vector{expected} && unbound == expected &&
           ending_order_ == std::vector<std::string>{"end", "unbound"} &&
           camera_refused_after_end_ && camera_accepted_ >= 5 &&
           camera_accepted_after_end_ == 0;
  }

  // Unbind mid-capture: the live stream ended once UNBOUND, before
  // OnUnbound(UNBOUND), and refuses frames.
  bool VerifyUnbind(alloy_capture_end_reason_t unbound) const {
    return !faulted_ && camera_requests_ == 1 && camera_starts_ == 1 &&
           camera_outcomes_ == std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED} &&
           camera_endings_ == std::vector{ALLOY_CAPTURE_END_UNBOUND} &&
           unbound == ALLOY_CAPTURE_END_UNBOUND &&
           ending_order_ == std::vector<std::string>{"end", "unbound"} &&
           camera_refused_after_end_ && camera_accepted_ >= 5 &&
           camera_accepted_after_end_ == 0;
  }

  // The microphone contract cases' controls: the latest microphone stream.
  bool MicrophoneControl(std::string_view action) {
    if (action == "VERIFY") {
      return VerifyMicrophone();
    }
    if (action == "UNBIND" && binding_) {
      binding_->Unbind();
      return true;
    }
    if (tones_.empty()) {
      return false;
    }
    const auto& stream = tones_.back().stream;
    if (action == "END" && !stream->IsEnded()) {
      stream->End();
      return true;
    }
    if (action == "REVOKE" && binding_) {
      binding_->RevokeGrants(stream->GetDocumentId(),
                             ALLOY_CAPTURE_KIND_MICROPHONE);
      return true;
    }
    return false;
  }

  // The microphone contract cases, at the page's result; the endings of the
  // page's last stream may still be on their way (the runner checks them).
  bool VerifyMicrophone() const {
    const std::string& mode = *options_.camera_mode;
    const auto admitted = std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED};
    if (faulted_ || camera_requests_ != 0 || camera_starts_ != 0) {
      return false;
    }
    if (mode == "mic-rebound") {
      // The binding made after the first one's OnUnbound captured.
      return microphone_requests_ == 1 && microphone_starts_ == 1 &&
             microphone_outcomes_ == admitted;
    }
    if (mode == "mic-app-end") {
      // End() ended the first stream REVOKED and dropped the grant: the
      // page's next getUserMedia asked again.
      return microphone_requests_ == 2 && microphone_starts_ == 2 &&
             microphone_outcomes_ == std::vector(2, ALLOY_CAPTURE_REQUEST_ADMITTED) &&
             !microphone_endings_.empty() &&
             microphone_endings_[0] == ALLOY_CAPTURE_END_REVOKED &&
             microphone_refused_after_end_;
    }
    if (mode == "mic-revoke") {
      // The second stream reused the grant (no request); RevokeGrants ended
      // both REVOKED; the third asked again.
      return microphone_requests_ == 2 && microphone_starts_ == 3 &&
             microphone_outcomes_ == std::vector(2, ALLOY_CAPTURE_REQUEST_ADMITTED) &&
             microphone_endings_.size() >= 2 &&
             microphone_endings_[0] == ALLOY_CAPTURE_END_REVOKED &&
             microphone_endings_[1] == ALLOY_CAPTURE_END_REVOKED;
    }
    return false;
  }

  alloy_capture_kind_t RemovalKind() const {
    return options_.camera_mode->starts_with("mic-") ? ALLOY_CAPTURE_KIND_MICROPHONE
                                                     : ALLOY_CAPTURE_KIND_CAMERA;
  }

  // v3 section 4, rows 4-5: with every slot held AcquireFrame returns null
  // on a live stream; a camera frame must be the device's format; a frame
  // is submitted once. The submitted frame is the page's frame 1.
  static bool CheckVideoWrites(AlloyCaptureVideoStream& stream) {
    const auto acquire = [&](int width, int height) {
      return stream.AcquireFrame(width, height, ALLOY_CAPTURE_PIXEL_FORMAT_NV12);
    };
    std::vector<CefRefPtr<AlloyCaptureFrame>> held;
    while (held.size() < 8) {
      auto frame = acquire(kCameraWidth, kCameraHeight);
      if (!frame) {
        break;
      }
      held.push_back(frame);
    }
    const bool busy = held.size() == 3 && !stream.IsEnded();
    held.clear();
    const bool format = !acquire(320, 180);
    auto frame = acquire(kCameraWidth, kCameraHeight);
    if (!frame) {
      return false;
    }
    const auto y = NumberedLuma(1, kCameraWidth, kCameraHeight);
    const std::vector<uint8_t> uv(kCameraWidth * kCameraHeight / 2, 128);
    frame->WritePlane(0, y.data(), kCameraWidth, kCameraWidth, kCameraHeight);
    frame->WritePlane(1, uv.data(), kCameraWidth, kCameraWidth, kCameraHeight / 2);
    frame->SetCaptureTimeUs(NowUs());
    return busy && format && frame->Submit() == ALLOY_CAPTURE_WRITE_ACCEPTED &&
           frame->Submit() == ALLOY_CAPTURE_WRITE_INVALID;
  }

  // The start cases, at the page's result (v3 section 4, row 2;
  // Clarifications 1 and 4). The page's own stop may still be on its way.
  bool VerifyStart() const {
    const std::string& mode = *options_.camera_mode;
    const bool microphone = mode.starts_with("mic-");
    const auto admitted = std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED};
    const auto failed = std::vector{ALLOY_CAPTURE_END_START_FAILED};
    if (faulted_ || (microphone ? camera_requests_ : microphone_requests_) != 0) {
      return false;
    }
    const auto& requests = microphone ? microphone_requests_ : camera_requests_;
    const auto& starts = microphone ? microphone_starts_ : camera_starts_;
    const auto& outcomes = microphone ? microphone_outcomes_ : camera_outcomes_;
    const auto& endings = microphone ? microphone_endings_ : camera_endings_;
    if (mode.ends_with("removal")) {
      // The removal dropped the grant: the republished device asked again,
      // and the page saw the two catalog changes (decision (f)).
      return requests == 2 && starts == 2 && generations_.size() == 2 &&
             generations_[1] == generations_[0] + 2 &&
             outcomes == std::vector(2, ALLOY_CAPTURE_REQUEST_ADMITTED) &&
             !endings.empty() && endings[0] == ALLOY_CAPTURE_END_DEVICE_REMOVED;
    }
    if (IsReconfigure(mode)) {
      // The grant covered the new format: no new request, a second start,
      // and the first stream ended RECONFIGURE; "reconfigure" delivered a
      // frame at the new size.
      return requests == 1 && outcomes == admitted && starts == 2 &&
             !endings.empty() && endings[0] == ALLOY_CAPTURE_END_RECONFIGURE &&
             (mode == "reconfigure-abort" || camera_accepted_ >= 6);
    }
    if (requests != 1 || starts != 1 || outcomes != admitted) {
      return false;
    }
    if (StartFailure(mode)) {
      return endings == failed;
    }
    if (mode.ends_with("writes")) {
      return writes_ok_;
    }
    if (mode == "mic-mute") {
      return mute_toggles_ == 2;  // One stream: the unmute didn't restart.
    }
    if (mode == "pick-other") {
      return camera_accepted_ >= 5;  // The picked camera delivered.
    }
    return retry_refusals_ == 2 && (microphone || camera_accepted_ >= 5);
  }

  // The combined cases, at the page's result (Note (4), Clarifications 6-7).
  bool VerifyCombined() const {
    const std::string& mode = *options_.camera_mode;
    constexpr uint32_t kBoth =
        ALLOY_CAPTURE_KIND_MICROPHONE | ALLOY_CAPTURE_KIND_CAMERA;
    const DeviceRequest open{kBoth, false, {}};
    const auto admitted = std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED};
    if (faulted_) {
      return false;
    }
    if (mode == "combined") {
      // One request for both kinds; both started.
      return device_requests_ == std::vector{open} &&
             microphone_outcomes_ == admitted && camera_outcomes_ == admitted &&
             microphone_starts_ == 1 && camera_starts_ == 1;
    }
    if (mode == "combined-reuse") {
      // The camera's grant held: the combined request asked about the
      // microphone only.
      return device_requests_ ==
                 std::vector<DeviceRequest>{
                     {ALLOY_CAPTURE_KIND_CAMERA, false, {}},
                     {ALLOY_CAPTURE_KIND_MICROPHONE, false, {}}} &&
             microphone_starts_ == 1 && camera_starts_ == 2;
    }
    if (mode == "combined-exact") {
      // After RevokeGrants, an exact microphone with an open camera: exact,
      // the other microphone refused, the requested one and any camera
      // accepted.
      return device_requests_ ==
                 std::vector<DeviceRequest>{
                     open, {kBoth, true, {kMicrophone}}} &&
             exact_swap_refused_ &&
             microphone_outcomes_ == std::vector(2, ALLOY_CAPTURE_REQUEST_ADMITTED) &&
             microphone_starts_ == 2 && camera_starts_ == 2 &&
             !microphone_endings_.empty() && !camera_endings_.empty() &&
             microphone_endings_[0] == ALLOY_CAPTURE_END_REVOKED &&
             camera_endings_[0] == ALLOY_CAPTURE_END_REVOKED;
    }
    if (mode == "combined-start-fail") {
      // Clarification 6: the camera's failed start fails the request; both
      // streams end START_FAILED.
      const auto failed = std::vector{ALLOY_CAPTURE_END_START_FAILED};
      return device_requests_ == std::vector{open} &&
             microphone_starts_ == 1 && camera_starts_ == 1 &&
             microphone_endings_ == failed && camera_endings_ == failed;
    }
    return false;
  }

  // Microphone unbind mid-capture: the live stream ended once UNBOUND,
  // before OnUnbound(UNBOUND), and refuses writes.
  bool VerifyMicrophoneUnbind(alloy_capture_end_reason_t unbound) const {
    return !faulted_ && microphone_requests_ == 1 && microphone_starts_ == 1 &&
           microphone_outcomes_ == std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED} &&
           microphone_endings_ == std::vector{ALLOY_CAPTURE_END_UNBOUND} &&
           unbound == ALLOY_CAPTURE_END_UNBOUND &&
           ending_order_ == std::vector<std::string>{"end", "unbound"} &&
           microphone_refused_after_end_;
  }

  bool DisplayControl(std::string_view action) {
    if (action == "VERIFY") {
      return VerifyDisplay();
    }
    if (action == "SETTLED") {
      return !display_ && !display_audio_;  // Every stream has ended.
    }
    if (!display_) {
      return false;
    }
    if (action == "START_FRAMES" && display_next_ == 1 && !display_frames_) {
      display_frames_ = true;
      display_due_us_ = NowUs() + 100000;
      wake_.notify_all();
      return true;
    }
    if (action == "AWAIT_REFRESH") {
      awaiting_refresh_ = true;
      return true;
    }
    if (action == "MUTE") {
      return Mute(*display_, true);
    }
    if (action == "SUBMIT_MUTED") {
      return SendDisplay(15);
    }
    if (action == "UNMUTE") {
      return Mute(*display_, false);
    }
    if (action == "SUBMIT_MUTED_UNMUTE") {
      return SendDisplay(15) && Mute(*display_, false);
    }
    if (action == "RESUME_FRAMES") {
      return SendDisplay(8);
    }
    if (action == "APP_END") {
      if (display_->IsEnded()) {
        return false;
      }
      display_->End();
      return true;
    }
    if (action == "START_AUDIO" && display_audio_ && !display_audio_running_) {
      display_audio_running_ = true;
      display_audio_due_us_ = NowUs();
      wake_.notify_all();
      return true;
    }
    return false;
  }

  bool VerifyDisplay() const {
    const std::string& mode = *options_.display_mode;
    if (faulted_) {
      return false;
    }
    if (mode == "no-activation") {
      return display_requests_ == 0 && display_starts_ == 0;
    }
    if (mode == "consent-denied") {
      return display_requests_ == 1 && display_starts_ == 0 &&
             display_outcomes_ == std::vector{ALLOY_CAPTURE_REQUEST_DENIED};
    }
    if (mode == "start-busy") {
      return display_requests_ == 1 && display_starts_ == 1 &&
             display_outcomes_ == std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED} &&
             display_endings_ == std::vector{ALLOY_CAPTURE_END_START_FAILED};
    }
    const bool admitted =
        display_requests_ == 1 && display_gestures_ == 1 &&
        display_starts_ == 1 &&
        display_outcomes_ == std::vector{ALLOY_CAPTURE_REQUEST_ADMITTED};
    if (mode == "capture" || mode == "constraints") {
      // A guest page's stop may still be on its way; the runner checks the
      // printed ending receipt once the session is closed.
      return admitted && refreshes_ >= 1 &&
             (display_endings_.empty() ||
              display_endings_ == std::vector{ALLOY_CAPTURE_END_TRACK_STOPPED});
    }
    if (mode == "audio") {
      // The page stops at the first level-10 packet, the 46th written.
      return admitted && display_audio_starts_ == 1 &&
             display_audio_frames_ >= 46 * kPacketFrames;
    }
    if (mode == "app-end") {
      return admitted &&
             display_endings_ == std::vector{ALLOY_CAPTURE_END_REVOKED};
    }
    if (mode == "audio-start-busy") {
      // Clarification 5: both streams of the request end START_FAILED.
      return admitted && display_audio_starts_ == 1 &&
             display_endings_ == std::vector(2, ALLOY_CAPTURE_END_START_FAILED);
    }
    return false;
  }

  // The app's mute: true when the stream takes it.
  bool Mute(auto& stream, bool muted) {
    if (stream.IsEnded()) {
      return false;
    }
    stream.SetMuted(muted);
    ++mute_toggles_;
    return true;
  }

  bool SendCamera(unsigned number) {
    camera_last_us_ = NowUs();
    const bool accepted =
        camera_ && SubmitNumbered(*camera_, number, camera_width_,
                                  camera_height_, ALLOY_CAPTURE_PIXEL_FORMAT_NV12,
                                  camera_last_us_);
    camera_accepted_ += accepted;
    camera_accepted_after_end_ += accepted && !camera_endings_.empty();
    return accepted;
  }

  // Frames 1-3 are ARGB at the initial size; later frames NV12 and larger.
  bool SendDisplay(unsigned number) {
    display_last_us_ = std::max(NowUs(), display_last_us_);
    return display_ &&
           (number <= 3
                ? SubmitNumbered(*display_, number, 320, 180,
                                 ALLOY_CAPTURE_PIXEL_FORMAT_ARGB8888,
                                 display_last_us_)
                : SubmitNumbered(*display_, number, 480, 272,
                                 ALLOY_CAPTURE_PIXEL_FORMAT_NV12,
                                 display_last_us_));
  }

  // Display audio: levels 1-10 of 2400 frames each (0.05 per level, both
  // channels), written as 1200-frame interleaved bursts, longer than a 10 ms
  // packet so Alloy re-chunks them. A burst that doesn't fit is retried.
  void SendDisplayAudio() {
    constexpr size_t kBurst = 1200;
    std::vector<float> pcm;
    for (size_t frame = display_audio_frames_;
         frame < display_audio_frames_ + kBurst; ++frame) {
      const float level = 0.05f * static_cast<float>(frame / 2400 + 1);
      pcm.insert(pcm.end(), {level, level});
    }
    if (display_audio_->Write(pcm.data(), kBurst, NowUs(), 0) ==
            ALLOY_CAPTURE_WRITE_ACCEPTED &&
        (display_audio_frames_ += kBurst) == 10 * 2400) {
      display_audio_running_ = false;
    }
  }

  // The pacing thread: tones every 10 ms, camera and display frames every
  // 100 ms, display audio every 25 ms.
  void Pace() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
      const uint64_t now = NowUs();
      for (auto& tone : tones_) {
        if (now >= tone.due_us) {
          tone.due_us = now + 10000;
          const auto pcm = NumberedTonePacket(tone.next);
          if (tone.stream->Write(pcm.data(), pcm.size(), now - 10000, 0) ==
              ALLOY_CAPTURE_WRITE_ACCEPTED) {
            ++tone.next;  // A write the page can't take yet is retried.
          }
        }
      }
      if (camera_frames_ && now >= camera_due_us_) {
        camera_due_us_ = now + 100000;
        // A live camera then repeats its last picture until it ends.
        if (SendCamera(std::min(camera_next_, 5u)) && ++camera_next_ == 6 &&
            !IsLiveCameraEnding()) {
          camera_frames_ = false;
        }
      }
      if (camera_resume_ && now >= camera_resume_us_) {
        camera_resume_ = false;
        SendCamera(6);
      }
      if (display_frames_ && now >= display_due_us_) {
        display_due_us_ = now + 100000;
        if (SendDisplay(display_next_) && ++display_next_ == 7) {
          display_frames_ = false;
          // The source is static from now on: the next refresh request gets
          // the current picture, as frame 7.
          awaiting_refresh_ = true;
        }
      }
      if (display_audio_running_ && display_audio_ &&
          now >= display_audio_due_us_) {
        display_audio_due_us_ = now + 25000;
        SendDisplayAudio();
      }
      wake_.wait_for(lock, std::chrono::milliseconds(2));
    }
  }

  const Options options_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stopping_ = false;
  bool faulted_ = false;
  CefRefPtr<AlloyCaptureBinding> binding_;
  std::optional<alloy_capture_end_reason_t> unbound_reason_;
  std::map<uint64_t, uint32_t> request_kinds_;
  bool hold_answers_ = false;
  std::vector<CefRefPtr<AlloyCaptureRequest>> held_;
  std::vector<uint64_t> ended_requests_;
  // Microphone.
  std::vector<Tone> tones_;
  int microphone_ends_ = 0;
  unsigned microphone_requests_ = 0;
  unsigned microphone_starts_ = 0;
  std::vector<alloy_capture_request_outcome_t> microphone_outcomes_;
  std::vector<alloy_capture_end_reason_t> microphone_endings_;
  bool microphone_refused_after_end_ = false;
  std::vector<uint64_t> failed_microphones_;  // Ended by the app's Fail.
  std::vector<DeviceRequest> device_requests_;
  bool exact_swap_refused_ = false;
  int retry_refusals_ = 0;
  bool writes_ok_ = false;
  int mute_toggles_ = 0;
  int camera_width_ = kCameraWidth;  // The current camera stream's format.
  int camera_height_ = kCameraHeight;
  std::vector<uint64_t> generations_;  // GetCatalogGeneration per request.
  // Camera.
  CefRefPtr<AlloyCaptureVideoStream> camera_;
  std::map<uint64_t, CefRefPtr<AlloyCaptureVideoStream>> cameras_;  // Live.
  unsigned camera_requests_ = 0;
  unsigned camera_starts_ = 0;
  unsigned camera_next_ = 1;
  bool camera_frames_ = false;
  bool camera_resume_ = false;
  uint64_t camera_due_us_ = 0;
  uint64_t camera_resume_us_ = 0;
  uint64_t camera_last_us_ = 0;
  std::vector<alloy_capture_request_outcome_t> camera_outcomes_;
  std::vector<alloy_capture_end_reason_t> camera_endings_;
  unsigned camera_accepted_ = 0;
  unsigned camera_accepted_after_end_ = 0;
  bool camera_refused_after_end_ = false;
  // Stream endings and OnUnbound, in order (camera and microphone).
  std::vector<std::string> ending_order_;
  // Display.
  CefRefPtr<AlloyCaptureVideoStream> display_;
  CefRefPtr<AlloyCaptureAudioStream> display_audio_;
  unsigned display_requests_ = 0;
  unsigned display_gestures_ = 0;
  unsigned display_starts_ = 0;
  unsigned display_audio_starts_ = 0;
  unsigned refreshes_ = 0;
  unsigned display_next_ = 1;
  bool display_frames_ = false;
  bool awaiting_refresh_ = false;
  bool display_audio_running_ = false;
  uint64_t display_due_us_ = 0;
  uint64_t display_audio_due_us_ = 0;
  uint64_t display_last_us_ = 0;
  size_t display_audio_frames_ = 0;
  std::vector<alloy_capture_request_outcome_t> display_outcomes_;
  std::vector<alloy_capture_end_reason_t> display_endings_;
  // Last: the pacing thread starts once every member above exists.
  std::thread pacer_;
  IMPLEMENT_REFCOUNTING(NumberedCapture);
};

}  // namespace alloy_fixture

#endif  // ALLOY_TOOLS_GUEST_TEST_SUPPORT_CAPTURE_FIXTURE_H_
