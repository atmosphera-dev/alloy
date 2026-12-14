// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// M8 Gap 2 (Clarification 9, Decision 2026-12-13 (i)) enumeration and
// devicechange capture provider fixture. Public API only, identical in regular
// and guest views.
#ifndef ALLOY_TOOLS_GUEST_TEST_SUPPORT_ENUMERATE_FIXTURE_H_
#define ALLOY_TOOLS_GUEST_TEST_SUPPORT_ENUMERATE_FIXTURE_H_

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "capture_fixture.h"
#include "include/alloy/alloy_capture.h"

namespace alloy_fixture {

class EnumerateCapture final : public AlloyCaptureProvider {
 public:
  explicit EnumerateCapture(std::string mode) : mode_(std::move(mode)) {}
  ~EnumerateCapture() override = default;

  bool Attach(CefRefPtr<AlloyCaptureBinding> binding) {
    std::lock_guard lock(mutex_);
    binding_ = binding;
    if (!binding) {
      return false;
    }
    return SetBaseCatalogLocked();
  }

  bool RunAction(const std::string& action) {
    std::lock_guard lock(mutex_);
    if (!binding_) {
      faulted_ = true;
      return false;
    }
    bool ok = false;
    if (action == "noop_then_add_mic") {
      ok = SetMicrophonesLocked({{"enum-mic-1", "Alloy Mic One", 1},
                                 {"enum-mic-2", "Alloy Mic Two", 2}}) &&
           SetCamerasLocked(
               {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", true},
                {"enum-cam-2", "Alloy Cam Two", "enum-grp-2", false}}) &&
           SetMicrophonesLocked({{"enum-mic-1", "Alloy Mic One", 1},
                                 {"enum-mic-2", "Alloy Mic Two", 2},
                                 {"enum-mic-3", "Alloy Mic Three", 1}});
    } else if (action == "rename_mic") {
      ok = SetMicrophonesLocked(
          {{"enum-mic-1", "Alloy Mic One", 1},
           {"enum-mic-2", "Alloy Mic Two Renamed", 2},
           {"enum-mic-3", "Alloy Mic Three", 1}});
    } else if (action == "remove_mic") {
      ok = SetMicrophonesLocked(
          {{"enum-mic-1", "Alloy Mic One", 1},
           {"enum-mic-2", "Alloy Mic Two Renamed", 2}});
    } else if (action == "add_cam") {
      ok = SetCamerasLocked(
          {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", true},
           {"enum-cam-2", "Alloy Cam Two", "enum-grp-2", false},
           {"enum-cam-3", "Alloy Cam Three", "enum-grp-3", false}});
    } else if (action == "rename_cam") {
      ok = SetCamerasLocked(
          {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", true},
           {"enum-cam-2", "Alloy Cam Two Renamed", "enum-grp-2", false},
           {"enum-cam-3", "Alloy Cam Three", "enum-grp-3", false}});
    } else if (action == "remove_cam") {
      ok = SetCamerasLocked(
          {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", true},
           {"enum-cam-2", "Alloy Cam Two Renamed", "enum-grp-2", false}});
    } else if (action == "noop_after") {
      ok = SetMicrophonesLocked(
               {{"enum-mic-1", "Alloy Mic One", 1},
                {"enum-mic-2", "Alloy Mic Two Renamed", 2}}) &&
           SetCamerasLocked(
               {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", false},
                {"enum-cam-2", "Alloy Cam Two Renamed", "enum-grp-2", false}});
    } else if (action == "ungranted_mutate_and_clear") {
      ok = SetMicrophonesLocked({{"enum-mic-1", "Alloy Mic One", 1},
                                 {"enum-mic-2", "Alloy Mic Two", 2},
                                 {"enum-mic-3", "Alloy Mic Three", 1}}) &&
           SetMicrophonesLocked({{"enum-mic-1", "Alloy Mic One", 1},
                                 {"enum-mic-2", "Alloy Mic Two Renamed", 2},
                                 {"enum-mic-3", "Alloy Mic Three", 1}}) &&
           SetCamerasLocked(
               {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", false},
                {"enum-cam-2", "Alloy Cam Two", "enum-grp-2", false},
                {"enum-cam-3", "Alloy Cam Three", "enum-grp-3", false}}) &&
           SetCamerasLocked(
               {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", false},
                {"enum-cam-2", "Alloy Cam Two Renamed", "enum-grp-2", false},
                {"enum-cam-3", "Alloy Cam Three", "enum-grp-3", false}}) &&
           SetMicrophonesLocked({});
    } else if (action == "restore_base") {
      ok = SetBaseCatalogLocked();
    } else if (action == "revoke_grants") {
      ok = active_document_ != 0;
      if (ok) {
        binding_->RevokeGrants(
            active_document_,
            static_cast<uint32_t>(ALLOY_CAPTURE_KIND_MICROPHONE) |
                static_cast<uint32_t>(ALLOY_CAPTURE_KIND_CAMERA));
      }
    } else if (action == "post_revoke_mutate_and_clear") {
      ok = SetMicrophonesLocked({{"enum-mic-1", "Alloy Mic One", 1},
                                 {"enum-mic-2", "Alloy Mic Two", 2},
                                 {"enum-mic-3", "Alloy Mic Three", 1}}) &&
           SetCamerasLocked(
               {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", false},
                {"enum-cam-2", "Alloy Cam Two", "enum-grp-2", false},
                {"enum-cam-3", "Alloy Cam Three", "enum-grp-3", false}}) &&
           SetMicrophonesLocked({});
    } else if (action == "post_nav_mutate_and_clear") {
      ok = SetMicrophonesLocked({{"enum-mic-1", "Alloy Mic One", 1},
                                 {"enum-mic-2", "Alloy Mic Two", 2},
                                 {"enum-mic-4", "Alloy Mic Four", 1}}) &&
           SetCamerasLocked(
               {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", false},
                {"enum-cam-2", "Alloy Cam Two", "enum-grp-2", false},
                {"enum-cam-4", "Alloy Cam Four", "enum-grp-4", false}}) &&
           SetMicrophonesLocked({});
    }
    if (!ok) {
      faulted_ = true;
      WriteLine("ALLOY_CAPTURE_FIXTURE_FAULT action=" + action);
    }
    return ok;
  }

  void OnCaptureRequest(CefRefPtr<AlloyCaptureRequest> request) override {
    auto selection = AlloyCreateCaptureSelection();
    const uint32_t kinds = request->GetKindsMask();
    std::string mic_id = "enum-mic-1";
    std::string cam_id = "enum-cam-1";
    std::vector<CefString> req_mics;
    request->GetRequestedDeviceIds(ALLOY_CAPTURE_KIND_MICROPHONE, req_mics);
    if (!req_mics.empty()) {
      mic_id = req_mics.front().ToString();
    }
    std::vector<CefString> req_cams;
    request->GetRequestedDeviceIds(ALLOY_CAPTURE_KIND_CAMERA, req_cams);
    if (!req_cams.empty()) {
      cam_id = req_cams.front().ToString();
    }
    bool ok = true;
    if (kinds & ALLOY_CAPTURE_KIND_MICROPHONE) {
      ok &= selection->SelectDevice(ALLOY_CAPTURE_KIND_MICROPHONE, mic_id);
    }
    if (kinds & ALLOY_CAPTURE_KIND_CAMERA) {
      ok &= selection->SelectDevice(ALLOY_CAPTURE_KIND_CAMERA, cam_id);
    }
    {
      std::lock_guard lock(mutex_);
      active_document_ = request->GetDocumentId();
    }
    if (!ok || !request->Allow(selection)) {
      std::lock_guard lock(mutex_);
      faulted_ = true;
      WriteLine("ALLOY_CAPTURE_FIXTURE_FAULT allow");
    }
  }

  void OnCaptureRequestEnded(uint64_t,
                             alloy_capture_request_outcome_t,
                             alloy_capture_end_reason_t) override {}

  void OnAudioStreamStart(CefRefPtr<AlloyCaptureAudioStream> stream) override {
    const int ch = stream->GetChannels() ? stream->GetChannels() : 1;
    if (!stream->Started(ch, 8)) {
      std::lock_guard lock(mutex_);
      faulted_ = true;
      WriteLine("ALLOY_CAPTURE_FIXTURE_FAULT audio-start");
    }
  }

  void OnVideoStreamStart(CefRefPtr<AlloyCaptureVideoStream> stream) override {
    if (!stream->Started(stream->GetWidth(), stream->GetHeight(),
                         stream->GetFrameRate(), stream->GetPixelFormat(), 2)) {
      std::lock_guard lock(mutex_);
      faulted_ = true;
      WriteLine("ALLOY_CAPTURE_FIXTURE_FAULT video-start");
    }
  }

  void OnRefreshRequested(uint64_t) override {}
  void OnStreamEnded(uint64_t, alloy_capture_end_reason_t) override {}
  void OnUnbound(alloy_capture_end_reason_t) override {
    std::lock_guard lock(mutex_);
    unbound_ = true;
  }

  bool faulted() const {
    std::lock_guard lock(mutex_);
    return faulted_;
  }

  void Unbind() {
    CefRefPtr<AlloyCaptureBinding> binding;
    {
      std::lock_guard lock(mutex_);
      binding = binding_;
    }
    if (binding) {
      binding->Unbind();
    }
  }

  bool settled() const {
    std::lock_guard lock(mutex_);
    return !binding_ || unbound_;
  }

 private:
  struct MicSpec {
    const char* id;
    const char* label;
    int channels;
  };
  struct CamSpec {
    const char* id;
    const char* label;
    const char* group_id;
    bool extra_format;
  };

  bool SetBaseCatalogLocked() {
    return SetMicrophonesLocked({{"enum-mic-1", "Alloy Mic One", 1},
                                 {"enum-mic-2", "Alloy Mic Two", 2}}) &&
           SetCamerasLocked(
               {{"enum-cam-1", "Alloy Cam One", "enum-grp-1", false},
                {"enum-cam-2", "Alloy Cam Two", "enum-grp-2", false}});
  }

  bool SetMicrophonesLocked(const std::vector<MicSpec>& specs) {
    std::vector<CefRefPtr<AlloyCaptureDevice>> list;
    list.reserve(specs.size());
    for (const auto& s : specs) {
      auto dev = AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_MICROPHONE, s.id,
                                          s.label, "");
      if (!dev || !dev->AddAudioFormat(48000, s.channels)) {
        return false;
      }
      list.push_back(dev);
    }
    return binding_->SetDevices(ALLOY_CAPTURE_KIND_MICROPHONE, list);
  }

  bool SetCamerasLocked(const std::vector<CamSpec>& specs) {
    std::vector<CefRefPtr<AlloyCaptureDevice>> list;
    list.reserve(specs.size());
    for (const auto& s : specs) {
      auto dev = AlloyCreateCaptureDevice(ALLOY_CAPTURE_KIND_CAMERA, s.id,
                                          s.label, s.group_id);
      if (!dev || !dev->AddVideoFormat(320, 180, 25.0f,
                                       ALLOY_CAPTURE_PIXEL_FORMAT_NV12)) {
        return false;
      }
      if (s.extra_format &&
          !dev->AddVideoFormat(160, 96, 25.0f,
                               ALLOY_CAPTURE_PIXEL_FORMAT_NV12)) {
        return false;
      }
      list.push_back(dev);
    }
    return binding_->SetDevices(ALLOY_CAPTURE_KIND_CAMERA, list);
  }

  const std::string mode_;
  mutable std::mutex mutex_;
  CefRefPtr<AlloyCaptureBinding> binding_;
  uint64_t active_document_ = 0;
  bool unbound_ = false;
  bool faulted_ = false;
  IMPLEMENT_REFCOUNTING(EnumerateCapture);
};

}  // namespace alloy_fixture

#endif  // ALLOY_TOOLS_GUEST_TEST_SUPPORT_ENUMERATE_FIXTURE_H_
