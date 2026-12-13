// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_capture_client.h"

#include <atomic>
#include <map>
#include <utility>

#include "base/functional/bind.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/guest_microphone_ring.h"

namespace alloy::capture {
namespace {
using guest::Feature;
using guest::Owner;
using guest::ProviderResult;

class Client final : public guest::ExtensionSink,
                     public GuestCaptureFeed,
                     public std::enable_shared_from_this<Client> {
 public:
  Client(guest::ExtensionEndpoint endpoint,
         scoped_refptr<base::SequencedTaskRunner> runner,
         std::shared_ptr<MicrophoneProvider> provider,
         std::shared_ptr<CameraProvider> camera,
         std::shared_ptr<DisplayProvider> display,
         GuestCaptureReady ready)
      : endpoint_(std::move(endpoint)), runner_(std::move(runner)),
        provider_(std::move(provider)), camera_(std::move(camera)),
        display_(std::move(display)), ready_(std::move(ready)) {}

  // Each catalog is sent only for a bound provider: microphone, then camera.
  bool Bind(std::vector<std::pair<std::string, std::string>> catalogs) {
    if (!endpoint_.attach(Feature::kCapture, shared_from_this())) {
      return false;
    }
    const uint64_t sent = guest::media::AppTimeUs();
    if (!endpoint_.call(Feature::kMedia, "clock", {},
        [weak = weak_from_this(), sent, catalogs = std::move(catalogs)](
            ProviderResult result, uint64_t guest_send, std::string text) mutable {
          const uint64_t received = guest::media::AppTimeUs();
          if (auto self = weak.lock()) {
            self->Post(&Client::OnClock, result, sent, guest_send, received,
                       std::move(text), std::move(catalogs));
          }
        })) {
      Retire();
      return false;
    }
    return true;
  }

  void Event(Owner, std::string operation, std::string payload) override {
    Post(&Client::OnEvent, std::move(operation), std::move(payload));
  }
  void Resource(guest::stream::Resource) override {}
  void OwnerChanged(Owner) override {}  // Picture generations don't own capture.
  void ViewRetired(uint64_t) override { Retire(); }
  void Retire() override { ViewEnded(guest::ViewEnd::kDisconnected); }
  // The session's cause decides the app-side ending: a closed view ends
  // everything VIEW_CLOSED, a lost connection DISCONNECTED. The first wins.
  void ViewEnded(guest::ViewEnd end) override {
    if (!retired_.exchange(true)) {
      Post(&Client::OnRetired, ViewEndReason(end));
    }
  }
  void Wait() override {}  // The app sequence may be closing this view itself.

 private:
  struct MicrophoneStream {
    MicrophoneStreamInfo info;
    scoped_refptr<AudioStreamStart> start;
    // Sent with the app's Started answer, written once the guest mapped it.
    std::unique_ptr<GuestMicrophoneRing> ring;
    std::unique_ptr<AudioPacketizer> packetizer;
    bool ring_mapped = false;
  };
  struct CameraStream {
    CameraStreamInfo info;
    scoped_refptr<VideoStreamStart> start;
    std::unique_ptr<VideoFramePool> pool;  // Set once the app started it.
  };
  struct DisplayStream {
    DisplayStreamInfo info;
    scoped_refptr<VideoStreamStart> start;
    std::unique_ptr<VideoFramePool> pool;  // Set once the app started it.
    // Audio streams: the ring is sent with the app's Started answer and
    // written once the guest has mapped it.
    scoped_refptr<AudioStreamStart> audio_start;
    std::unique_ptr<GuestMicrophoneRing> ring;
    std::unique_ptr<AudioPacketizer> packetizer;
    bool ring_mapped = false;
  };

  template <typename Method, typename... Args>
  void Post(Method method, Args&&... args) {
    runner_->PostTask(FROM_HERE, base::BindOnce(
        [](std::shared_ptr<Client> self, Method invoke, std::decay_t<Args>... stored) {
          ((*self).*invoke)(std::move(stored)...);
        }, shared_from_this(), method, std::forward<Args>(args)...));
  }

  void OnClock(ProviderResult result, uint64_t sent, uint64_t guest_send,
               uint64_t received, std::string text,
               std::vector<std::pair<std::string, std::string>> catalogs) {
    if (retired_) {
      return;
    }
    uint64_t guest_receive;
    if (result == ProviderResult::kOk && guest::ParseUnsigned(text, &guest_receive)) {
      clock_ = mapping_.Observe(sent, guest_receive, guest_send, received);
    }
    if (!clock_) {
      Ready(false);
      return;
    }
    SendCatalogs(std::move(catalogs), true);
  }

  // Ordered on the call lane; ready reports whether every catalog was taken.
  void SendCatalogs(std::vector<std::pair<std::string, std::string>> catalogs,
                    bool ok) {
    if (!ok || catalogs.empty() || retired_) {
      Ready(ok);
      return;
    }
    auto [operation, payload] = std::move(catalogs.front());
    catalogs.erase(catalogs.begin());
    if (!endpoint_.call(Feature::kCapture, std::move(operation), std::move(payload),
        [weak = weak_from_this(), rest = std::move(catalogs)](
            ProviderResult status, uint64_t, std::string) mutable {
          if (auto self = weak.lock()) {
            self->Post(&Client::SendCatalogs, std::move(rest),
                       status == ProviderResult::kOk);
          }
        })) {
      Ready(false);
    }
  }

  void Ready(bool ok) {
    auto ready = std::move(ready_);
    if (ready) {
      ready(ok && !retired_,
            ok && !retired_ ? shared_from_this()
                                                     : nullptr);
    }
  }

  void OnEvent(std::string operation, std::string payload) {
    if (retired_ || !clock_) {
      return;
    }
    if (camera_ && operation.starts_with("camera-")) {
      OnCameraEvent(operation, payload);
      return;
    }
    if (display_ && operation.starts_with("display-")) {
      OnDisplayEvent(operation, payload);
      return;
    }
    if (provider_ && operation.starts_with("microphone-")) {
      OnMicrophoneEvent(operation, payload);
    }
  }

  // ---- Microphone part. Provider callbacks run on this sequence only.
  void OnMicrophoneEvent(const std::string& operation, const std::string& payload) {
    if (operation == kMicrophoneRequest) {
      if (auto info = UnpackMicrophoneRequest(payload)) MicrophoneRequest(std::move(*info));
    } else if (operation == kMicrophoneRequestEnded) {
      if (const auto end = UnpackCameraRequestEnd(payload)) MicrophoneRequestEnded(*end);
    } else if (operation == kMicrophoneStart) {
      if (auto info = UnpackMicrophoneStart(payload)) MicrophoneStart(std::move(*info));
    } else if (operation == kMicrophoneEnd) {
      if (const auto end = UnpackCameraEnd(payload)) MicrophoneEnded(end->owner, end->reason);
    } else if (operation == kMicrophoneUnbound && payload.empty()) {
      MicrophoneUnbound();
    }
  }

  void MicrophoneRequest(MicrophoneRequestInfo info) {
    const auto owner = info.owner;
    if (microphone_requests_.contains(owner.request)) {
      return;
    }
    auto consent = std::make_shared<DeviceConsent>(
        info.candidates,
        base::BindOnce([](std::weak_ptr<Client> weak, Owner original,
                          std::optional<std::string> id) {
          if (auto self = weak.lock()) {
            self->Post(&Client::SendMicrophoneConsent, original, id.value_or(""));
          }
        }, weak_from_this(), owner));
    microphone_requests_.emplace(owner.request, std::make_pair(owner, consent));
    provider_->OnCaptureRequest(info, std::move(consent));
  }

  void SendMicrophoneConsent(Owner owner, std::string device) {
    const auto found = microphone_requests_.find(owner.request);
    if (retired_ || found == microphone_requests_.end() ||
        found->second.first != owner) {
      return;
    }
    microphone_requests_.erase(found);
    std::string payload;
    if (PackCameraConsent(owner, device, &payload)) {
      endpoint_.call(Feature::kCapture, kMicrophoneConsent, std::move(payload), {});
    }
  }

  void MicrophoneRequestEnded(const CameraRequestEnd& end) {
    if (const auto found = microphone_requests_.find(end.owner.request);
        found != microphone_requests_.end() && found->second.first == end.owner) {
      if (auto consent = found->second.second.lock()) consent->Cancel();
      microphone_requests_.erase(found);
    }
    provider_->OnCaptureRequestEnded(end.owner.request, end.outcome, end.reason);
  }

  void MicrophoneStart(MicrophoneStreamInfo info) {
    const auto id = info.owner.generation;
    if (microphone_streams_.contains(id)) {
      return;
    }
    // Clarification 4: Started must keep the device's channel count.
    auto start = base::MakeRefCounted<AudioStreamStart>(
        info.channels, runner_,
        base::BindOnce(&Client::OnMicrophoneStartAnswer, weak_from_this(),
                       info.owner));
    microphone_streams_.emplace(id, MicrophoneStream{info, start});
    provider_->OnAudioStreamStart(info, std::move(start));
  }

  static void OnMicrophoneStartAnswer(std::weak_ptr<Client> weak, Owner owner,
                                      AudioStreamStart::Result result) {
    if (auto self = weak.lock()) self->MicrophoneStartAnswer(owner, std::move(result));
  }

  // A valid Started sends the ring once, carrying the settings; the guest
  // starts the stream when it maps the ring, or fails it.
  void MicrophoneStartAnswer(Owner owner, AudioStreamStart::Result result) {
    auto* stream = FindMicrophone(owner);
    if (retired_ || !stream || stream->ring) {
      return;
    }
    stream->start = nullptr;
    std::string payload;
    if (result.has_value()) {
      auto ring = std::make_unique<GuestMicrophoneRing>(owner, *clock_);
      if (ring->Configure(result->channels, result->capacity) &&
          PackDisplayAudioRing(owner, *result, &payload)) {
        auto fd = ring->DuplicateRing();
        stream->ring = std::move(ring);
        stream->packetizer = std::make_unique<AudioPacketizer>(result->channels);
        if (endpoint_.capture_resource(guest::kMicrophoneRingOperation,
                std::move(payload), std::move(fd),
                [weak = weak_from_this(), owner](ProviderResult status, uint64_t,
                                                 std::string) {
                  if (auto self = weak.lock()) {
                    self->Post(&Client::OnMicrophoneRing, owner,
                               status == ProviderResult::kOk);
                  }
                })) {
          return;
        }
      }
      result = base::unexpected(CaptureStartFailure::kError);
    }
    if (PackCameraFail(owner, result.error(), &payload)) {
      endpoint_.call(Feature::kCapture, kMicrophoneFail, std::move(payload), {});
    }
  }

  // A refused ring has already failed the start in the guest; its ending
  // follows from there.
  void OnMicrophoneRing(Owner owner, bool mapped) {
    auto* stream = FindMicrophone(owner);
    if (!retired_ && stream && stream->ring && mapped) {
      stream->ring_mapped = true;
    }
  }

  MicrophoneStream* FindMicrophone(Owner owner) {
    const auto found = microphone_streams_.find(owner.generation);
    return found != microphone_streams_.end() && found->second.info.owner == owner
               ? &found->second : nullptr;
  }

  void MicrophoneEnded(Owner owner, CaptureEndReason reason) {
    if (!FindMicrophone(owner)) {
      return;
    }
    EndMicrophone(std::move(microphone_streams_.extract(owner.generation).mapped()),
                  reason);
  }

  // The app sees each stream end once, from the guest or from disconnection.
  void EndMicrophone(MicrophoneStream stream, CaptureEndReason reason) {
    if (stream.start) stream.start->Cancel();
    if (stream.ring) stream.ring->Retire();
    provider_->OnStreamEnded(stream.info.owner.generation, reason);
  }

  void MicrophoneUnbound() {
    if (microphone_unbound_) {
      return;
    }
    microphone_unbound_ = true;
    for (auto& [id, request] : microphone_requests_) {
      if (auto consent = request.second.lock()) consent->Cancel();
    }
    microphone_requests_.clear();
    while (!microphone_streams_.empty()) {
      EndMicrophone(
          std::move(microphone_streams_.extract(microphone_streams_.begin()).mapped()),
          CaptureEndReason::kUnbound);
    }
    provider_->OnUnbound();
  }

  // ---- Camera part. Provider callbacks run on this sequence only.
  void OnCameraEvent(const std::string& operation, const std::string& payload) {
    if (operation == kCameraRequest) {
      if (auto info = UnpackCameraRequest(payload)) CameraRequest(std::move(*info));
    } else if (operation == kCameraRequestEnded) {
      if (const auto end = UnpackCameraRequestEnd(payload)) CameraRequestEnded(*end);
    } else if (operation == kCameraStart) {
      if (auto info = UnpackCameraStart(payload)) CameraStart(std::move(*info));
    } else if (operation == kCameraEnd) {
      if (const auto end = UnpackCameraEnd(payload)) CameraEnded(end->owner, end->reason);
    } else if (operation == kCameraUnbound && payload.empty()) {
      CameraUnbound();
    }
  }

  void CameraRequest(CameraRequestInfo info) {
    const auto owner = info.owner;
    if (camera_requests_.contains(owner.request)) {
      return;
    }
    auto consent = std::make_shared<DeviceConsent>(
        info.candidates,
        base::BindOnce([](std::weak_ptr<Client> weak, Owner original,
                          std::optional<std::string> id) {
          if (auto self = weak.lock()) {
            self->Post(&Client::SendCameraConsent, original, id.value_or(""));
          }
        }, weak_from_this(), owner));
    camera_requests_.emplace(owner.request, std::make_pair(owner, consent));
    camera_->OnCaptureRequest(info, std::move(consent));
  }

  void SendCameraConsent(Owner owner, std::string device) {
    const auto found = camera_requests_.find(owner.request);
    if (retired_ || found == camera_requests_.end() || found->second.first != owner) {
      return;
    }
    camera_requests_.erase(found);
    std::string payload;
    if (PackCameraConsent(owner, device, &payload)) {
      endpoint_.call(Feature::kCapture, kCameraConsent, std::move(payload), {});
    }
  }

  void CameraRequestEnded(const CameraRequestEnd& end) {
    if (const auto found = camera_requests_.find(end.owner.request);
        found != camera_requests_.end() && found->second.first == end.owner) {
      if (auto consent = found->second.second.lock()) consent->Cancel();
      camera_requests_.erase(found);
    }
    camera_->OnCaptureRequestEnded(end.owner.request, end.outcome, end.reason);
  }

  void CameraStart(CameraStreamInfo info) {
    const auto id = info.owner.generation;
    if (camera_streams_.contains(id)) {
      return;
    }
    auto start = base::MakeRefCounted<VideoStreamStart>(
        info.requested_format, runner_,
        base::BindOnce(&Client::OnCameraStartAnswer, weak_from_this(), info.owner));
    camera_streams_.emplace(id, CameraStream{info, start, nullptr});
    camera_->OnStreamStart(info, std::move(start));
  }

  static void OnCameraStartAnswer(std::weak_ptr<Client> weak, Owner owner,
                                  VideoStreamStart::Result result) {
    if (auto self = weak.lock()) self->CameraStartAnswer(owner, std::move(result));
  }

  void CameraStartAnswer(Owner owner, VideoStreamStart::Result result) {
    auto* stream = FindCamera(owner);
    if (retired_ || !stream || stream->pool) {
      return;
    }
    stream->start = nullptr;
    std::string payload;
    if (result.has_value()) {
      std::vector<VideoFrameFormat> frames;
      for (const auto& format : stream->info.formats) frames.push_back(format.frame);
      stream->pool = VideoFramePool::Create(owner, result->capacity, frames);
      if (stream->pool && PackCameraStarted(owner, *result, &payload)) {
        endpoint_.call(Feature::kCapture, kCameraStarted, std::move(payload), {});
        return;
      }
      result = base::unexpected(CaptureStartFailure::kError);
    }
    if (PackCameraFail(owner, result.error(), &payload)) {
      endpoint_.call(Feature::kCapture, kCameraFail, std::move(payload), {});
    }
  }

  CameraStream* FindCamera(Owner owner) {
    const auto found = camera_streams_.find(owner.generation);
    return found != camera_streams_.end() && found->second.info.owner == owner
               ? &found->second : nullptr;
  }

  void CameraEnded(Owner owner, CaptureEndReason reason) {
    if (!FindCamera(owner)) {
      return;
    }
    EndCamera(std::move(camera_streams_.extract(owner.generation).mapped()), reason);
  }

  // The app sees each stream end once, from the guest or from disconnection.
  void EndCamera(CameraStream stream, CaptureEndReason reason) {
    if (stream.start) stream.start->Cancel();
    if (stream.pool) stream.pool->Retire();
    camera_->OnStreamEnded(stream.info.owner.generation, reason);
  }

  void CameraUnbound() {
    if (camera_unbound_) {
      return;
    }
    camera_unbound_ = true;
    for (auto& [id, request] : camera_requests_) {
      if (auto consent = request.second.lock()) consent->Cancel();
    }
    camera_requests_.clear();
    while (!camera_streams_.empty()) {
      EndCamera(std::move(camera_streams_.extract(camera_streams_.begin()).mapped()),
                CaptureEndReason::kUnbound);
    }
    camera_->OnUnbound();
  }

  // ---- Display part. Provider callbacks run on this sequence only.
  void OnDisplayEvent(const std::string& operation, const std::string& payload) {
    if (operation == kDisplayRequest) {
      if (auto info = UnpackDisplayRequest(payload)) DisplayRequest(std::move(*info));
    } else if (operation == kDisplayRequestEnded) {
      if (const auto end = UnpackCameraRequestEnd(payload)) DisplayRequestEnded(*end);
    } else if (operation == kDisplayStart) {
      if (auto info = UnpackDisplayStart(payload)) DisplayStart(std::move(*info));
    } else if (operation == kDisplayAudioStart) {
      if (auto info = UnpackDisplayStart(payload)) DisplayAudioStart(std::move(*info));
    } else if (operation == kDisplayRefresh) {
      const auto owner = UnpackDisplayOwner(payload);
      auto* stream = owner ? FindDisplay(*owner) : nullptr;
      if (stream && stream->pool) display_->OnRefreshRequested(owner->generation);
    } else if (operation == kDisplayEnd) {
      if (const auto end = UnpackCameraEnd(payload)) DisplayEnded(end->owner, end->reason);
    } else if (operation == kDisplayUnbound && payload.empty()) {
      DisplayUnbound();
    }
  }

  void DisplayRequest(DisplayRequestInfo info) {
    const auto owner = info.owner;
    if (display_requests_.contains(owner.request)) {
      return;
    }
    // Audio of the chosen source only where the page asked for it.
    auto consent = std::make_shared<DisplayConsent>(
        info.audio_requested,
        base::BindOnce([](std::weak_ptr<Client> weak, Owner original,
                          std::optional<DisplaySelection> selection) {
          if (auto self = weak.lock()) {
            self->Post(&Client::SendDisplayConsent, original, std::move(selection));
          }
        }, weak_from_this(), owner));
    display_requests_.emplace(owner.request, std::make_pair(owner, consent));
    display_->OnCaptureRequest(info, std::move(consent));
  }

  void SendDisplayConsent(Owner owner, std::optional<DisplaySelection> selection) {
    const auto found = display_requests_.find(owner.request);
    if (retired_ || found == display_requests_.end() || found->second.first != owner) {
      return;
    }
    display_requests_.erase(found);
    std::string payload;
    if (PackDisplayConsent(owner, selection, &payload)) {
      endpoint_.call(Feature::kCapture, kDisplayConsent, std::move(payload), {});
    }
  }

  void DisplayRequestEnded(const CameraRequestEnd& end) {
    if (const auto found = display_requests_.find(end.owner.request);
        found != display_requests_.end() && found->second.first == end.owner) {
      if (auto consent = found->second.second.lock()) consent->Cancel();
      display_requests_.erase(found);
    }
    display_->OnCaptureRequestEnded(end.owner.request, end.outcome, end.reason);
  }

  void DisplayStart(DisplayStreamInfo info) {
    const auto id = info.owner.generation;
    if (display_streams_.contains(id)) {
      return;
    }
    auto start = base::MakeRefCounted<VideoStreamStart>(
        std::nullopt, runner_,
        base::BindOnce(&Client::OnDisplayStartAnswer, weak_from_this(), info.owner));
    display_streams_.emplace(id, DisplayStream{info, start, nullptr});
    display_->OnVideoStreamStart(info, std::move(start));
  }

  static void OnDisplayStartAnswer(std::weak_ptr<Client> weak, Owner owner,
                                   VideoStreamStart::Result result) {
    if (auto self = weak.lock()) self->DisplayStartAnswer(owner, std::move(result));
  }

  void DisplayStartAnswer(Owner owner, VideoStreamStart::Result result) {
    auto* stream = FindDisplay(owner);
    if (retired_ || !stream || stream->pool) {
      return;
    }
    stream->start = nullptr;
    std::string payload;
    if (result.has_value()) {
      stream->pool = VideoFramePool::CreateForDisplay(owner, result->capacity);
      if (stream->pool && PackCameraStarted(owner, *result, &payload)) {
        endpoint_.call(Feature::kCapture, kDisplayStarted, std::move(payload), {});
        return;
      }
      result = base::unexpected(CaptureStartFailure::kError);
    }
    if (PackCameraFail(owner, result.error(), &payload)) {
      endpoint_.call(Feature::kCapture, kDisplayFail, std::move(payload), {});
    }
  }

  void DisplayAudioStart(DisplayStreamInfo info) {
    const auto id = info.owner.generation;
    if (display_streams_.contains(id)) {
      return;
    }
    info.kind = DisplayStreamKind::kAudio;
    auto start = base::MakeRefCounted<AudioStreamStart>(
        runner_,
        base::BindOnce(&Client::OnDisplayAudioStartAnswer, weak_from_this(), info.owner));
    DisplayStream stream{info};
    stream.audio_start = start;
    display_streams_.emplace(id, std::move(stream));
    display_->OnAudioStreamStart(info, std::move(start));
  }

  static void OnDisplayAudioStartAnswer(std::weak_ptr<Client> weak, Owner owner,
                                        AudioStreamStart::Result result) {
    if (auto self = weak.lock()) self->DisplayAudioStartAnswer(owner, std::move(result));
  }

  // A valid Started sends the ring once, carrying the settings; the guest
  // starts the stream when it maps the ring, or fails it.
  void DisplayAudioStartAnswer(Owner owner, AudioStreamStart::Result result) {
    auto* stream = FindDisplay(owner);
    if (retired_ || !stream || stream->ring ||
        stream->info.kind != DisplayStreamKind::kAudio) {
      return;
    }
    stream->audio_start = nullptr;
    std::string payload;
    if (result.has_value()) {
      auto ring = std::make_unique<GuestMicrophoneRing>(owner, *clock_);
      if (ring->Configure(result->channels, result->capacity) &&
          PackDisplayAudioRing(owner, *result, &payload)) {
        auto fd = ring->DuplicateRing();
        stream->ring = std::move(ring);
        stream->packetizer = std::make_unique<AudioPacketizer>(result->channels);
        if (endpoint_.capture_resource(guest::kDisplayAudioRingOperation,
                std::move(payload), std::move(fd),
                [weak = weak_from_this(), owner](ProviderResult status, uint64_t,
                                                 std::string) {
                  if (auto self = weak.lock()) {
                    self->Post(&Client::OnDisplayAudioRing, owner,
                               status == ProviderResult::kOk);
                  }
                })) {
          return;
        }
      }
      result = base::unexpected(CaptureStartFailure::kError);
    }
    if (PackCameraFail(owner, result.error(), &payload)) {
      endpoint_.call(Feature::kCapture, kDisplayFail, std::move(payload), {});
    }
  }

  // A refused ring has already failed the start in the guest; its ending
  // follows from there.
  void OnDisplayAudioRing(Owner owner, bool mapped) {
    auto* stream = FindDisplay(owner);
    if (!retired_ && stream && stream->ring && mapped) {
      stream->ring_mapped = true;
    }
  }

  // The app ring of a microphone or display audio stream, by owner.
  GuestMicrophoneRing* FindAudioRing(Owner owner) {
    if (auto* microphone = FindMicrophone(owner)) {
      return microphone->ring.get();
    }
    auto* display = FindDisplay(owner);
    return display ? display->ring.get() : nullptr;
  }

  void ReleaseAudio(GuestMicrophoneCredit expected, ProviderResult result,
                    std::string response) {
    auto* ring = FindAudioRing(expected.owner);
    const auto returned = UnpackGuestMicrophoneCredit(response);
    if (ring && result == ProviderResult::kOk && returned &&
        returned->owner == expected.owner && returned->index == expected.index) {
      ring->Release(*returned);
    }
  }

  // Whether the app may address a display stream: a started video pool or a
  // mapped audio ring.
  static bool IsDisplayStarted(const DisplayStream& stream) {
    return stream.pool || stream.ring_mapped;
  }

  DisplayStream* FindDisplay(Owner owner) {
    const auto found = display_streams_.find(owner.generation);
    return found != display_streams_.end() && found->second.info.owner == owner
               ? &found->second : nullptr;
  }

  void DisplayEnded(Owner owner, CaptureEndReason reason) {
    if (!FindDisplay(owner)) {
      return;
    }
    EndDisplay(std::move(display_streams_.extract(owner.generation).mapped()),
               reason);
  }

  // The app sees each stream end once, from the guest or from disconnection.
  void EndDisplay(DisplayStream stream, CaptureEndReason reason) {
    if (stream.start) stream.start->Cancel();
    if (stream.audio_start) stream.audio_start->Cancel();
    if (stream.pool) stream.pool->Retire();
    if (stream.ring) stream.ring->Retire();
    display_->OnStreamEnded(stream.info.owner.generation, reason);
  }

  void DisplayUnbound() {
    if (display_unbound_) {
      return;
    }
    display_unbound_ = true;
    for (auto& [id, request] : display_requests_) {
      if (auto consent = request.second.lock()) consent->Cancel();
    }
    display_requests_.clear();
    while (!display_streams_.empty()) {
      EndDisplay(std::move(display_streams_.extract(display_streams_.begin()).mapped()),
                 CaptureEndReason::kUnbound);
    }
    display_->OnUnbound();
  }

  // The app's pool for a started camera or display stream; IDs don't collide.
  VideoFramePool* FindPool(uint64_t stream_id) {
    if (const auto camera = camera_streams_.find(stream_id);
        camera != camera_streams_.end()) {
      return camera->second.pool.get();
    }
    const auto display = display_streams_.find(stream_id);
    return display != display_streams_.end() ? display->second.pool.get() : nullptr;
  }

  // Sends an owner-only display control for a started display stream.
  bool DisplayControl(uint64_t stream_id, const char* operation) {
    const auto found = display_streams_.find(stream_id);
    std::string payload;
    return !retired_ && found != display_streams_.end() &&
           IsDisplayStarted(found->second) &&
           PackDisplayOwner(found->second.info.owner, &payload) &&
           endpoint_.call(Feature::kCapture, operation, std::move(payload), {});
  }

  // Sends an owner-only microphone control for a started microphone stream.
  bool MicrophoneControl(uint64_t stream_id, const char* operation) {
    const auto found = microphone_streams_.find(stream_id);
    std::string payload;
    return !retired_ && found != microphone_streams_.end() &&
           found->second.ring_mapped &&
           PackDisplayOwner(found->second.info.owner, &payload) &&
           endpoint_.call(Feature::kCapture, operation, std::move(payload), {});
  }

  bool EndStream(uint64_t stream_id) override {
    return microphone_streams_.contains(stream_id)
               ? MicrophoneControl(stream_id, kMicrophoneStop)
               : DisplayControl(stream_id, kDisplayStop);
  }
  bool FailStream(uint64_t stream_id) override {
    return microphone_streams_.contains(stream_id)
               ? MicrophoneControl(stream_id, kMicrophoneDeviceError)
               : DisplayControl(stream_id, kDisplayDeviceError);
  }
  AudioWriteResult WriteAudio(uint64_t stream_id,
                              const float* interleaved,
                              size_t frames,
                              base::TimeTicks first_sample,
                              uint32_t frames_lost_before) override {
    if (retired_) {
      return AudioWriteResult::kEnded;
    }
    if (const auto found = microphone_streams_.find(stream_id);
        found != microphone_streams_.end()) {
      auto& stream = found->second;
      return WriteRing(stream.ring.get(), stream.packetizer.get(),
                       stream.ring_mapped, kMicrophonePacket, interleaved,
                       frames, first_sample, frames_lost_before);
    }
    const auto found = display_streams_.find(stream_id);
    if (found == display_streams_.end()) {
      return AudioWriteResult::kEnded;
    }
    auto& stream = found->second;
    return WriteRing(stream.ring.get(), stream.packetizer.get(),
                     stream.ring_mapped, kDisplayAudioPacket, interleaved,
                     frames, first_sample, frames_lost_before);
  }

  // Re-chunks one app write into the stream's ring (v3 section 4, row 3).
  // Until the guest has mapped the ring, writes find no free slots.
  AudioWriteResult WriteRing(GuestMicrophoneRing* ring,
                             AudioPacketizer* packetizer,
                             bool mapped,
                             const char* operation,
                             const float* interleaved,
                             size_t frames,
                             base::TimeTicks first_sample,
                             uint32_t frames_lost_before) {
    if (!packetizer) {
      return AudioWriteResult::kInvalid;  // Video, or audio before Started.
    }
    std::vector<MicrophonePacket> packets;
    const auto result = packetizer->Write(
        interleaved, frames, first_sample, frames_lost_before,
        mapped ? ring->FreeSlots() : 0, &packets);
    // Loss is published on the ring's watermark when it happens, so a stop
    // right after it still counts it (2A (k)).
    ring->CommitGap(packetizer->TakePendingGap());
    for (auto& packet : packets) {
      SendAudio(*ring, operation, std::move(packet));
    }
    return result;
  }

  // The ring counts a packet it can't commit as a gap on its watermark.
  void SendAudio(GuestMicrophoneRing& ring, const char* operation,
                 MicrophonePacket packet) {
    const auto credit = ring.Write(std::move(packet));
    std::string payload;
    if (credit && PackGuestMicrophoneCredit(*credit, &payload)) {
      endpoint_.call(Feature::kCapture, operation, std::move(payload),
          [weak = weak_from_this(), expected = *credit](ProviderResult result,
                                                         uint64_t, std::string response) {
            if (auto self = weak.lock()) {
              self->Post(&Client::ReleaseAudio, expected, result,
                         std::move(response));
            }
          });
    }
  }

  // GuestCaptureFeed, on the provider sequence.
  bool WriteFrame(uint64_t stream_id, VideoFrameFormat format,
                  base::span<const GuestVideoPlane> planes,
                  base::TimeTicks captured) override {
    auto* pool = FindPool(stream_id);
    const bool display = display_streams_.contains(stream_id);
    const auto layout = VideoFrameLayout::ForFormat(format);
    const auto app_us = captured.since_origin().InMicroseconds();
    const auto session_us = app_us > 0 && clock_
                                ? guest::media::MapAppTime(*clock_, app_us)
                                : std::nullopt;
    if (retired_ || !pool || !layout || !session_us ||
        layout->plane_count != planes.size()) {
      return false;
    }
    const auto slot = pool->Acquire(format);
    if (!slot) {
      return false;
    }
    for (size_t i = 0; i < layout->plane_count; ++i) {
      const auto& plane = layout->planes[i];
      if (!pool->WritePlane(slot->credit, i, planes[i].bytes, planes[i].stride,
                            plane.stride, plane.rows)) {
        pool->Abandon(slot->credit);
        return false;
      }
    }
    if (pool->Submit(slot->credit) != VideoFramePool::SubmitResult::kAccepted) {
      return false;
    }
    auto fd = pool->DuplicateHandle(slot->credit);
    if (!fd.is_valid()) {
      return true;  // Muted: accepted, counted as dropped, never sent.
    }
    std::string payload;
    const auto credit = slot->credit;
    if (!PackCameraFrame({credit, format, *session_us}, &payload) ||
        !endpoint_.capture_resource(display ? guest::kDisplayFrameOperation
                                            : guest::kCameraFrameOperation,
            std::move(payload), std::move(fd),
            [weak = weak_from_this(), credit](ProviderResult result, uint64_t,
                                              std::string receipt) {
              if (auto self = weak.lock()) {
                self->Post(&Client::OnFrameReceipt, credit, result,
                           std::move(receipt));
              }
            })) {
      pool->Release(credit);
      return false;
    }
    return true;
  }

  // The guest returns the exact credit once it no longer reads the slot.
  // A refusal or cancellation also means the slot isn't read.
  void OnFrameReceipt(VideoFrameCredit credit, ProviderResult result,
                      std::string receipt) {
    auto* pool = FindPool(credit.owner.generation);
    if (!pool ||
        (result == ProviderResult::kOk && UnpackCameraCredit(receipt) != credit)) {
      return;
    }
    pool->Release(credit);
  }

  // Clarification 3 for an audio stream: muted writes are dropped and
  // counted here, and the guest mutes the page's track at once.
  bool SetAudioMuted(Owner owner, AudioPacketizer* packetizer, bool mapped,
                     const char* operation, bool muted) {
    std::string payload;
    if (retired_ || !packetizer || !mapped ||
        !PackCameraMute(owner, muted, &payload)) {
      return false;
    }
    packetizer->SetMuted(muted);
    return endpoint_.call(Feature::kCapture, operation, std::move(payload), {});
  }

  bool SetMuted(uint64_t stream_id, bool muted) override {
    if (const auto microphone = microphone_streams_.find(stream_id);
        microphone != microphone_streams_.end()) {
      auto& stream = microphone->second;
      return SetAudioMuted(stream.info.owner, stream.packetizer.get(),
                           stream.ring_mapped, kMicrophoneMute, muted);
    }
    if (const auto display = display_streams_.find(stream_id);
        display != display_streams_.end() &&
        display->second.info.kind == DisplayStreamKind::kAudio) {
      auto& stream = display->second;
      return SetAudioMuted(stream.info.owner, stream.packetizer.get(),
                           stream.ring_mapped, kDisplayMute, muted);
    }
    auto* pool = FindPool(stream_id);
    const auto camera = camera_streams_.find(stream_id);
    const bool is_camera = camera != camera_streams_.end();
    const auto owner = is_camera ? camera->second.info.owner
                       : pool    ? display_streams_.at(stream_id).info.owner
                                 : Owner();
    std::string payload;
    return !retired_ && pool && pool->SetMuted(muted) &&
           PackCameraMute(owner, muted, &payload) &&
           endpoint_.call(Feature::kCapture, is_camera ? kCameraMute : kDisplayMute,
                          std::move(payload), {});
  }

  static CaptureEndReason ViewEndReason(guest::ViewEnd end) {
    return end == guest::ViewEnd::kClosed ? CaptureEndReason::kViewClosed
                                          : CaptureEndReason::kDisconnected;
  }

  void OnRetired(CaptureEndReason reason) {
    if (provider_) {
      // 2A (o): without the guest, the app side ends from its own state, with
      // the session's cause (the Note of 2026-12-12).
      for (auto& [id, request] : microphone_requests_) {
        if (auto consent = request.second.lock()) consent->Cancel();
        provider_->OnCaptureRequestEnded(id, CaptureRequestOutcome::kCancelled,
                                         reason);
      }
      microphone_requests_.clear();
      while (!microphone_streams_.empty()) {
        EndMicrophone(
            std::move(microphone_streams_.extract(microphone_streams_.begin()).mapped()),
            reason);
      }
      if (!std::exchange(microphone_unbound_, true)) provider_->OnUnbound();
    }
    if (camera_) {
      // 2A (o): without the guest, the app side ends from its own state, with
      // the session's cause (the Note of 2026-12-12).
      for (auto& [id, request] : camera_requests_) {
        if (auto consent = request.second.lock()) consent->Cancel();
        camera_->OnCaptureRequestEnded(id, CaptureRequestOutcome::kCancelled,
                                       reason);
      }
      camera_requests_.clear();
      while (!camera_streams_.empty()) {
        EndCamera(std::move(camera_streams_.extract(camera_streams_.begin()).mapped()),
                  reason);
      }
      if (!std::exchange(camera_unbound_, true)) camera_->OnUnbound();
    }
    if (display_) {
      for (auto& [id, request] : display_requests_) {
        if (auto consent = request.second.lock()) consent->Cancel();
        display_->OnCaptureRequestEnded(id, CaptureRequestOutcome::kCancelled,
                                        reason);
      }
      display_requests_.clear();
      while (!display_streams_.empty()) {
        EndDisplay(std::move(display_streams_.extract(display_streams_.begin()).mapped()),
                   reason);
      }
      if (!std::exchange(display_unbound_, true)) display_->OnUnbound();
    }
    Ready(false);
  }

  const guest::ExtensionEndpoint endpoint_;
  const scoped_refptr<base::SequencedTaskRunner> runner_;
  const std::shared_ptr<MicrophoneProvider> provider_;
  const std::shared_ptr<CameraProvider> camera_;
  const std::shared_ptr<DisplayProvider> display_;
  GuestCaptureReady ready_;
  std::atomic<bool> retired_{false};
  guest::media::ClockMapping mapping_;
  std::optional<guest::media::ClockSample> clock_;
  std::map<uint64_t, std::pair<Owner, std::weak_ptr<DeviceConsent>>>
      microphone_requests_;
  std::map<uint64_t, MicrophoneStream> microphone_streams_;
  bool microphone_unbound_ = false;
  std::map<uint64_t, std::pair<Owner, std::weak_ptr<DeviceConsent>>> camera_requests_;
  std::map<uint64_t, CameraStream> camera_streams_;
  bool camera_unbound_ = false;
  std::map<uint64_t, std::pair<Owner, std::weak_ptr<DisplayConsent>>> display_requests_;
  std::map<uint64_t, DisplayStream> display_streams_;
  bool display_unbound_ = false;
};

}  // namespace

bool BindGuestCapture(guest::ExtensionEndpoint endpoint,
                      scoped_refptr<base::SequencedTaskRunner> runner,
                      GuestCaptureProviders providers,
                      GuestCaptureReady ready) {
  if (!runner || (!providers.microphone && !providers.camera && !providers.display) ||
      !endpoint.attach || !endpoint.call || !endpoint.capture_resource) {
    return false;
  }
  std::vector<std::pair<std::string, std::string>> catalogs;
  if (providers.microphone) {
    std::vector<std::string> fields;
    for (auto& device : providers.microphones) {
      fields.push_back(std::move(device.id));
      fields.push_back(std::move(device.label));
      fields.push_back(std::to_string(device.channels));
    }
    std::string list;
    std::string payload;
    if (!guest::PackFields(fields, &list) ||
        !guest::PackFields({std::to_string(providers.microphones.size()),
                            std::move(list)}, &payload)) {
      return false;
    }
    catalogs.emplace_back(kMicrophoneCatalog, std::move(payload));
  }
  if (providers.camera) {
    std::string payload;
    if (!IsValidCameraCatalog(providers.cameras) ||
        !PackCameraCatalog(providers.cameras, &payload)) {
      return false;
    }
    catalogs.emplace_back(kCameraCatalog, std::move(payload));
  }
  if (providers.display) {
    // Display has no catalog: the app chooses a source per request.
    catalogs.emplace_back(kDisplayBind, std::string());
  }
  return std::make_shared<Client>(std::move(endpoint), std::move(runner),
                                  std::move(providers.microphone),
                                  std::move(providers.camera),
                                  std::move(providers.display), std::move(ready))
      ->Bind(std::move(catalogs));
}

}  // namespace alloy::capture
