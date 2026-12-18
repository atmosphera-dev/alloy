// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_capture_client.h"

#include <atomic>
#include <map>
#include <utility>

#include "base/functional/bind.h"
#include "base/memory/raw_ptr.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/guest_microphone_ring.h"
#include "brave/alloy/guest/capture/guest_playout_reference.h"
#include "brave/alloy/guest/capture/video_stream_front.h"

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
         std::function<void(CaptureEndReason)> ended,
         GuestCaptureReady ready)
      : endpoint_(std::move(endpoint)), runner_(std::move(runner)),
        provider_(std::move(provider)), camera_(std::move(camera)),
        display_(std::move(display)), ended_(std::move(ended)),
        ready_(std::move(ready)) {}

  // Each catalog is sent only for a bound provider: microphone, then camera.
  bool Bind(std::vector<std::pair<std::string, std::string>> catalogs) {
    if (!endpoint_.attach(Feature::kCapture, shared_from_this())) {
      return false;
    }
    const uint64_t sent = guest::media::AppTimeUs();
    if (!endpoint_.call(Feature::kCapture, guest::kCaptureClockOperation, {},
        [weak = weak_from_this(), sent, catalogs = std::move(catalogs)](
            ProviderResult result, uint64_t guest_send, std::string text) mutable {
          const uint64_t received = guest::media::AppTimeUs();
          if (auto self = weak.lock()) {
            self->Post(&Client::OnClock, result, sent, guest_send, received,
                       std::move(text), std::move(catalogs));
          }
        })) {
      // The binder returns null: nothing reaches the providers, and the
      // view's slot is free again.
      retired_ = true;
      released_ = true;
      Detach();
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
      Post(&Client::OnViewGone, ViewEndReason(end));
    } else {
      // A refused binding was waiting for the guest's answer; the view is
      // gone, so no event of the binding can follow.
      Post(&Client::Released);
    }
  }
  void Wait() override {}  // The app sequence may be closing this view itself.

 private:
  struct ReferenceAttachment {
    uint64_t serial;
    scoped_refptr<PlayoutReferenceFront> front;
    PlayoutReferenceFront::ConsumerId consumer;
    std::unique_ptr<GuestMicrophoneRing> ring;
    bool mapped = false;
    // A packet couldn't be committed: a discontinuity before the next one.
    bool discontinuity = false;
  };
  enum class PendingAudioControl { kNone, kStop, kDeviceError };
  struct MicrophoneStream {
    MicrophoneStreamInfo info;
    scoped_refptr<AudioStreamStart> start;
    // Sent with the app's Started answer, written once the guest mapped it.
    std::shared_ptr<GuestMicrophoneRing> ring;
    // The app's any-thread writer (gap 5); re-chunks once Started.
    scoped_refptr<AudioStreamFront> front;
    bool ring_mapped = false;
    PendingAudioControl pending_control = PendingAudioControl::kNone;
  };
  struct CameraStream {
    CameraStreamInfo info;
    scoped_refptr<VideoStreamStart> start;
    // The app's any-thread frame slots (gap 5); a pool once Started.
    scoped_refptr<VideoStreamFront> front;
    bool started = false;  // The guest was told the app started it.
  };
  struct DisplayStream {
    DisplayStreamInfo info;
    scoped_refptr<VideoStreamStart> start;
    // Video streams: the app's any-thread frame slots (gap 5).
    scoped_refptr<VideoStreamFront> front;
    bool started = false;  // The guest was told the app started it.
    // Audio streams: the ring is sent with the app's Started answer and
    // written once the guest has mapped it.
    scoped_refptr<AudioStreamStart> audio_start;
    std::shared_ptr<GuestMicrophoneRing> ring;
    scoped_refptr<AudioStreamFront> audio_front;
    bool ring_mapped = false;
    PendingAudioControl pending_control = PendingAudioControl::kNone;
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
      Refused();
      return;
    }
    SendCatalogs(std::move(catalogs), true);
  }

  // Ordered on the call lane; ready reports whether every catalog was taken.
  void SendCatalogs(std::vector<std::pair<std::string, std::string>> catalogs,
                    bool ok) {
    if (retired_) {
      return;  // The view's ending already answered the bind.
    }
    if (!ok) {
      Refused();
      return;
    }
    if (catalogs.empty()) {
      Ready(true);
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
      Refused();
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

  // Clarification 8: the guest refused the bind after the binder returned
  // (a refused catalog or display bind, a malformed clock answer, or a
  // session that closes mid-bind). The binding ends DISCONNECTED at once,
  // exactly once; the guest drops whatever it had bound, and the view's
  // slot is free once it answered.
  void Refused() {
    if (retired_.exchange(true)) {
      return;
    }
    DetachReference(/*tell_guest=*/false);
    const bool sent = SendUnbind();
    OnRetired(CaptureEndReason::kDisconnected);
    if (!sent) {
      Released();  // The session is closing; nothing more comes.
    }
  }

  // The unbind goes in order with the binding's calls; its answer comes
  // after every bound kind's "-unbound" event.
  bool SendUnbind() {
    return endpoint_.call(
        Feature::kCapture, kCaptureUnbind, {},
        [weak = weak_from_this()](ProviderResult, uint64_t, std::string) {
          if (auto self = weak.lock()) {
            self->Post(&Client::UnbindAnswered);
          }
        });
  }

  // The guest is done with the binding: a kind that didn't report its
  // "-unbound" ends here, then the view's slot is freed.
  void UnbindAnswered() {
    if (provider_) MicrophoneUnbound();
    if (camera_) CameraUnbound();
    if (display_) DisplayUnbound();
    Released();
  }

  // No event of this binding can follow: the guest answered its unbind or
  // the view is gone. The view's capture slot is freed first, then each
  // kind's OnUnbound runs, so the binding's final OnUnbound lets the app
  // bind the view again.
  void Released() {
    if (std::exchange(released_, true)) {
      return;
    }
    Detach();
    auto unbounds = std::move(deferred_unbounds_);
    deferred_unbounds_.clear();
    for (auto& unbound : unbounds) {
      unbound();
    }
  }

  void Detach() {
    if (endpoint_.detach) {
      endpoint_.detach(Feature::kCapture, this);
    }
  }

  // A kind's OnUnbound waits for Released.
  template <typename KindProvider>
  void KindUnbound(const std::shared_ptr<KindProvider>& provider) {
    if (released_) {
      provider->OnUnbound();
    } else {
      deferred_unbounds_.push_back([provider] { provider->OnUnbound(); });
    }
  }

  void OnEvent(std::string operation, std::string payload) {
    if (retired_ || !clock_) {
      return;
    }
    if (operation == kDeviceRequest) {
      if (auto info = UnpackDeviceRequest(payload)) DeviceRequest(std::move(*info));
      return;
    }
    if (operation == kDeviceRequestEnded) {
      if (const auto end = UnpackCameraRequestEnd(payload)) DeviceRequestEnded(*end);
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

  // ---- Device requests (microphone and/or camera). One request that
  // combines kinds is asked of the microphone's provider; the public binder
  // makes that one provider for every kind.
  DeviceRequestProvider* RequestProviderFor(const DeviceRequestInfo& info) const {
    if (!info.microphones.empty()) {
      return provider_.get();
    }
    return camera_.get();
  }

  void DeviceRequest(DeviceRequestInfo info) {
    const auto owner = info.owner;
    auto* provider = RequestProviderFor(info);
    if (!provider || device_requests_.contains(owner.request)) {
      return;
    }
    auto consent = std::make_shared<DeviceConsent>(
        info.microphones, info.cameras,
        base::BindOnce([](std::weak_ptr<Client> weak, Owner original,
                          std::optional<DeviceSelection> selection) {
          if (auto self = weak.lock()) {
            self->Post(&Client::SendDeviceConsent, original,
                       selection.value_or(DeviceSelection()));
          }
        }, weak_from_this(), owner));
    device_requests_.emplace(owner.request, DeviceRequestState{owner, consent, provider});
    provider->OnCaptureRequest(info, std::move(consent));
  }

  void SendDeviceConsent(Owner owner, DeviceSelection selection) {
    const auto found = device_requests_.find(owner.request);
    if (retired_ || found == device_requests_.end() ||
        found->second.owner != owner) {
      return;
    }
    // Keep the request: it still ends once, from the guest.
    found->second.consent.reset();
    std::string payload;
    if (PackDeviceConsent(owner, selection, &payload)) {
      endpoint_.call(Feature::kCapture, kDeviceConsent, std::move(payload), {});
    }
  }

  void DeviceRequestEnded(const CameraRequestEnd& end) {
    const auto found = device_requests_.find(end.owner.request);
    if (found == device_requests_.end() || found->second.owner != end.owner) {
      return;
    }
    auto request = std::move(found->second);
    device_requests_.erase(found);
    if (auto consent = request.consent.lock()) consent->Cancel();
    request.provider->OnCaptureRequestEnded(end.owner.request, end.outcome,
                                            end.reason);
  }

  // A kind's unbinding: the guest ended its requests first.
  void ForgetDeviceRequests(const DeviceRequestProvider* provider) {
    std::erase_if(device_requests_, [provider](auto& entry) {
      if (entry.second.provider.get() != provider) {
        return false;
      }
      if (auto consent = entry.second.consent.lock()) consent->Cancel();
      return true;
    });
  }

  // ---- Microphone part. Provider callbacks run on this sequence only.
  void OnMicrophoneEvent(const std::string& operation, const std::string& payload) {
    if (operation == kMicrophoneStart) {
      if (auto info = UnpackMicrophoneStart(payload)) MicrophoneStart(std::move(*info));
    } else if (operation == kMicrophoneEnd) {
      if (const auto end = UnpackCameraEnd(payload)) MicrophoneEnded(end->owner, end->reason);
    } else if (operation == kMicrophoneUnbound && payload.empty()) {
      MicrophoneUnbound();
    }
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
    MicrophoneStream stream{info, start};
    stream.front = MakeAudioFront(info.owner, kMicrophonePacket);
    start->AttachFront(stream.front);
    microphone_streams_.emplace(id, std::move(stream));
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
      auto ring = std::make_shared<GuestMicrophoneRing>(owner, *clock_);
      base::ScopedFD fd;
      if (ring->Configure(result->channels, result->capacity) &&
          PackDisplayAudioRing(owner, *result, &payload) &&
          (fd = ring->DuplicateRing()).is_valid()) {
        stream->ring = std::move(ring);
        StartRingFront(*stream->front, stream->ring, result->channels);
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
        stream->front->End();
        stream->ring.reset();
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
      const auto pending = std::exchange(stream->pending_control,
                                         PendingAudioControl::kNone);
      if (pending != PendingAudioControl::kNone) {
        SendOwnerControl(owner, pending == PendingAudioControl::kStop
                                    ? kMicrophoneStop
                                    : kMicrophoneDeviceError);
        return;
      }
      stream->front->AddFreeSlots(stream->ring->FreeSlots());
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
    stream.front->End();
    if (stream.ring) stream.ring->Retire();
    provider_->OnStreamEnded(stream.info.owner.generation, reason);
  }

  void MicrophoneUnbound() {
    if (microphone_unbound_) {
      return;
    }
    microphone_unbound_ = true;
    ForgetDeviceRequests(provider_.get());
    while (!microphone_streams_.empty()) {
      EndMicrophone(
          std::move(microphone_streams_.extract(microphone_streams_.begin()).mapped()),
          CaptureEndReason::kUnbound);
    }
    KindUnbound(provider_);
  }

  // ---- Camera part. Provider callbacks run on this sequence only.
  void OnCameraEvent(const std::string& operation, const std::string& payload) {
    if (operation == kCameraStart) {
      if (auto info = UnpackCameraStart(payload)) CameraStart(std::move(*info));
    } else if (operation == kCameraEnd) {
      if (const auto end = UnpackCameraEnd(payload)) CameraEnded(end->owner, end->reason);
    } else if (operation == kCameraUnbound && payload.empty()) {
      CameraUnbound();
    }
  }

  void CameraStart(CameraStreamInfo info) {
    const auto id = info.owner.generation;
    if (camera_streams_.contains(id)) {
      return;
    }
    auto start = base::MakeRefCounted<VideoStreamStart>(
        info.requested_format, runner_,
        base::BindOnce(&Client::OnCameraStartAnswer, weak_from_this(), info.owner));
    std::vector<VideoFrameFormat> frames;
    for (const auto& format : info.formats) frames.push_back(format.frame);
    auto front = MakeVideoFront(info.owner, std::move(frames));
    start->AttachFront(front);
    camera_streams_.emplace(id, CameraStream{info, start, std::move(front)});
    camera_->OnStreamStart(info, std::move(start));
  }

  static void OnCameraStartAnswer(std::weak_ptr<Client> weak, Owner owner,
                                  VideoStreamStart::Result result) {
    if (auto self = weak.lock()) self->CameraStartAnswer(owner, std::move(result));
  }

  void CameraStartAnswer(Owner owner, VideoStreamStart::Result result) {
    auto* stream = FindCamera(owner);
    if (retired_ || !stream || stream->started) {
      return;
    }
    stream->start = nullptr;
    std::string payload;
    if (result.has_value()) {
      // Started created the front's pool; a pool failure answered ERROR.
      if (PackCameraStarted(owner, *result, &payload)) {
        stream->started = true;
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
    stream.front->End();
    camera_->OnStreamEnded(stream.info.owner.generation, reason);
  }

  void CameraUnbound() {
    if (camera_unbound_) {
      return;
    }
    camera_unbound_ = true;
    ForgetDeviceRequests(camera_.get());
    while (!camera_streams_.empty()) {
      EndCamera(std::move(camera_streams_.extract(camera_streams_.begin()).mapped()),
                CaptureEndReason::kUnbound);
    }
    KindUnbound(camera_);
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
      if (stream && stream->started) display_->OnRefreshRequested(owner->generation);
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
    // Keep the request until DisplayRequestEnded or retirement so a view close
    // before the guest's event still delivers OnCaptureRequestEnded once.
    found->second.second.reset();
    std::string payload;
    if (PackDisplayConsent(owner, selection, &payload)) {
      endpoint_.call(Feature::kCapture, kDisplayConsent, std::move(payload), {});
    }
  }

  void DisplayRequestEnded(const CameraRequestEnd& end) {
    const auto found = display_requests_.find(end.owner.request);
    if (found == display_requests_.end() || found->second.first != end.owner) {
      return;
    }
    auto consent = found->second.second.lock();
    display_requests_.erase(found);
    if (consent) consent->Cancel();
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
    auto front = MakeVideoFront(info.owner, std::nullopt);
    start->AttachFront(front);
    display_streams_.emplace(id, DisplayStream{info, start, std::move(front)});
    display_->OnVideoStreamStart(info, std::move(start));
  }

  static void OnDisplayStartAnswer(std::weak_ptr<Client> weak, Owner owner,
                                   VideoStreamStart::Result result) {
    if (auto self = weak.lock()) self->DisplayStartAnswer(owner, std::move(result));
  }

  void DisplayStartAnswer(Owner owner, VideoStreamStart::Result result) {
    auto* stream = FindDisplay(owner);
    if (retired_ || !stream || stream->started) {
      return;
    }
    stream->start = nullptr;
    std::string payload;
    if (result.has_value()) {
      // Started created the front's pool; a pool failure answered ERROR.
      if (PackCameraStarted(owner, *result, &payload)) {
        stream->started = true;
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
    stream.audio_front = MakeAudioFront(info.owner, kDisplayAudioPacket);
    start->AttachFront(stream.audio_front);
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
      auto ring = std::make_shared<GuestMicrophoneRing>(owner, *clock_);
      base::ScopedFD fd;
      if (ring->Configure(result->channels, result->capacity) &&
          PackDisplayAudioRing(owner, *result, &payload) &&
          (fd = ring->DuplicateRing()).is_valid()) {
        stream->ring = std::move(ring);
        StartRingFront(*stream->audio_front, stream->ring, result->channels);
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
        stream->audio_front->End();
        stream->ring.reset();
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
      const auto pending = std::exchange(stream->pending_control,
                                         PendingAudioControl::kNone);
      if (pending != PendingAudioControl::kNone) {
        SendOwnerControl(owner, pending == PendingAudioControl::kStop
                                    ? kDisplayStop
                                    : kDisplayDeviceError);
        return;
      }
      stream->audio_front->AddFreeSlots(stream->ring->FreeSlots());
    }
  }

  // The app ring and front of a microphone or display audio stream.
  struct AudioRing {
    GuestMicrophoneRing* ring = nullptr;
    AudioStreamFront* front = nullptr;
  };
  AudioRing FindAudioRing(Owner owner) {
    if (auto* microphone = FindMicrophone(owner)) {
      return {microphone->ring.get(), microphone->front.get()};
    }
    auto* display = FindDisplay(owner);
    return display ? AudioRing{display->ring.get(), display->audio_front.get()}
                   : AudioRing{};
  }

  // A returned slot frees what the ring can now commit in order; the front
  // mirrors that count.
  void ReleaseAudio(GuestMicrophoneCredit expected, ProviderResult result,
                    std::string response) {
    const auto [ring, front] = FindAudioRing(expected.owner);
    const auto returned = UnpackGuestMicrophoneCredit(response);
    if (ring && result == ProviderResult::kOk && returned &&
        returned->owner == expected.owner && returned->index == expected.index) {
      const size_t before = ring->FreeSlots();
      ring->Release(*returned);
      if (ring->FreeSlots() > before) {
        front->AddFreeSlots(ring->FreeSlots() - before);
      }
    }
  }

  // Whether the app may address a display stream: a started video pool or a
  // mapped audio ring.
  static bool IsDisplayStarted(const DisplayStream& stream) {
    return stream.started || stream.ring_mapped;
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
    if (stream.front) stream.front->End();
    if (stream.audio_front) stream.audio_front->End();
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
    KindUnbound(display_);
  }

  // The front of a camera or display video stream; IDs don't collide.
  VideoStreamFront* FindVideoFront(uint64_t stream_id) {
    if (const auto camera = camera_streams_.find(stream_id);
        camera != camera_streams_.end()) {
      return camera->second.front.get();
    }
    const auto display = display_streams_.find(stream_id);
    return display != display_streams_.end() ? display->second.front.get()
                                              : nullptr;
  }

  bool SendOwnerControl(Owner owner, const char* operation) {
    std::string payload;
    return Sending() && PackDisplayOwner(owner, &payload) &&
           endpoint_.call(Feature::kCapture, operation, std::move(payload), {});
  }

  // Sends an owner-only display control for a started display stream, or
  // retains an audio stream's terminal control while ring mapping is in flight.
  bool DisplayControl(uint64_t stream_id,
                      const char* operation,
                      PendingAudioControl pending) {
    const auto found = display_streams_.find(stream_id);
    if (!Sending() || found == display_streams_.end()) {
      return false;
    }
    auto& stream = found->second;
    if (IsDisplayStarted(stream)) {
      return SendOwnerControl(stream.info.owner, operation);
    }
    if (stream.info.kind == DisplayStreamKind::kAudio && stream.ring &&
        stream.pending_control == PendingAudioControl::kNone) {
      stream.pending_control = pending;
      return true;
    }
    return false;
  }

  // Sends an owner-only microphone control for a started microphone stream,
  // or retains it while ring mapping is in flight.
  bool MicrophoneControl(uint64_t stream_id,
                         const char* operation,
                         PendingAudioControl pending) {
    const auto found = microphone_streams_.find(stream_id);
    if (!Sending() || found == microphone_streams_.end()) {
      return false;
    }
    auto& stream = found->second;
    if (stream.ring_mapped) {
      return SendOwnerControl(stream.info.owner, operation);
    }
    if (stream.ring && stream.pending_control == PendingAudioControl::kNone) {
      stream.pending_control = pending;
      return true;
    }
    return false;
  }

  // Sends an owner-only camera control for a started camera stream.
  bool CameraControl(uint64_t stream_id, const char* operation) {
    const auto found = camera_streams_.find(stream_id);
    return found != camera_streams_.end() && found->second.started &&
           SendOwnerControl(found->second.info.owner, operation);
  }

  bool EndStream(uint64_t stream_id) override {
    if (microphone_streams_.contains(stream_id)) {
      return MicrophoneControl(stream_id, kMicrophoneStop,
                               PendingAudioControl::kStop);
    }
    return camera_streams_.contains(stream_id)
               ? CameraControl(stream_id, kCameraStop)
               : DisplayControl(stream_id, kDisplayStop,
                                PendingAudioControl::kStop);
  }
  bool FailStream(uint64_t stream_id) override {
    if (microphone_streams_.contains(stream_id)) {
      return MicrophoneControl(stream_id, kMicrophoneDeviceError,
                               PendingAudioControl::kDeviceError);
    }
    return camera_streams_.contains(stream_id)
               ? CameraControl(stream_id, kCameraDeviceError)
               : DisplayControl(stream_id, kDisplayDeviceError,
                                PendingAudioControl::kDeviceError);
  }
  // The feed's write by stream ID, on this sequence; the stream's front
  // takes the same write from any thread.
  AudioWriteResult WriteAudio(uint64_t stream_id,
                              const float* interleaved,
                              size_t frames,
                              base::TimeTicks first_sample,
                              uint32_t frames_lost_before) override {
    if (!Sending()) {
      return AudioWriteResult::kEnded;
    }
    AudioStreamFront* front = nullptr;
    if (const auto found = microphone_streams_.find(stream_id);
        found != microphone_streams_.end()) {
      front = found->second.front.get();
    } else if (const auto display = display_streams_.find(stream_id);
               display != display_streams_.end()) {
      front = display->second.audio_front.get();
      if (!front) {
        return AudioWriteResult::kInvalid;  // A video stream.
      }
    } else {
      return AudioWriteResult::kEnded;
    }
    return front->Write(interleaved, frames, first_sample, frames_lost_before);
  }

  // An audio stream's any-thread writer. Its re-chunked packets arrive here
  // in write order; until the guest has mapped the ring, writes find no free
  // slots (v3 section 4, row 3).
  scoped_refptr<AudioStreamFront> MakeAudioFront(Owner owner,
                                                 const char* operation) {
    return base::MakeRefCounted<AudioStreamFront>(
        runner_,
        base::BindRepeating(&Client::OnAudioFront, weak_from_this(), owner,
                            operation));
  }

  static void StartRingFront(AudioStreamFront& front,
                             std::shared_ptr<GuestMicrophoneRing> ring,
                             int channels) {
    front.SetGapPublisher(base::BindRepeating(
        [](const std::shared_ptr<GuestMicrophoneRing>& ring,
           MicrophonePacketGap gap) { ring->RecordGap(gap); },
        std::move(ring)));
    front.Start(channels);
  }

  static void OnAudioFront(std::weak_ptr<Client> weak, Owner owner,
                           const char* operation,
                           std::vector<MicrophonePacket> packets,
                           MicrophonePacketGap gap) {
    if (auto self = weak.lock()) {
      self->DeliverAudio(owner, operation, std::move(packets), gap);
    }
  }

  // The watermark already includes this loss. Attach it here, after any
  // earlier packets, so it annotates only PCM accepted after the loss.
  void DeliverAudio(Owner owner, const char* operation,
                    std::vector<MicrophonePacket> packets,
                    MicrophonePacketGap gap) {
    const auto [ring, front] = FindAudioRing(owner);
    if (!Sending() || !ring) {
      return;  // Ended: nothing more is delivered.
    }
    for (auto& packet : packets) {
      if (!SendAudio(*ring, operation, std::move(packet))) {
        // No ring slot was committed; return the front's reserved credit.
        front->AddFreeSlots(1);
      }
    }
    ring->AttachRecordedGap(gap);
  }

  // Returns false when ring.Write() rejected the packet without committing a
  // slot (the ring already counted it as a gap on its watermark).
  bool SendAudio(GuestMicrophoneRing& ring, const char* operation,
                 MicrophonePacket packet) {
    const auto credit = ring.Write(std::move(packet));
    if (!credit) {
      return false;
    }
    std::string payload;
    if (PackGuestMicrophoneCredit(*credit, &payload)) {
      endpoint_.call(Feature::kCapture, operation, std::move(payload),
          [weak = weak_from_this(), expected = *credit](ProviderResult result,
                                                         uint64_t, std::string response) {
            if (auto self = weak.lock()) {
              self->Post(&Client::ReleaseAudio, expected, result,
                         std::move(response));
            }
          });
    }
    return true;
  }

  bool Sending() const { return !retired_ && !unbinding_; }

  // A video stream's any-thread frame slots; its submitted frames arrive
  // here in submit order. Camera streams take their device's formats,
  // display streams (no formats) any format per frame.
  scoped_refptr<VideoStreamFront> MakeVideoFront(
      Owner owner, std::optional<std::vector<VideoFrameFormat>> formats) {
    return base::MakeRefCounted<VideoStreamFront>(
        runner_, owner, std::move(formats),
        base::BindRepeating(&Client::OnVideoFront, weak_from_this()));
  }

  static void OnVideoFront(std::weak_ptr<Client> weak,
                           scoped_refptr<VideoStreamFront> front,
                           SubmittedVideoFrame frame) {
    if (auto self = weak.lock()) {
      self->SendFrame(std::move(front), frame);
    } else {
      front->ReleaseSlot(frame.slot.credit);
    }
  }

  // GuestCaptureFeed, on the provider sequence.
  bool WriteFrame(uint64_t stream_id, VideoFrameFormat format,
                  base::span<const GuestVideoPlane> planes,
                  base::TimeTicks captured) override {
    auto* front = FindVideoFront(stream_id);
    return Sending() && front && SessionTimeUs(captured) &&
           WriteVideoFrame(*front, format, planes, captured,
                           VideoColorSpace::kBt709Limited);
  }

  std::optional<uint64_t> SessionTimeUs(base::TimeTicks captured) const {
    const auto app_us = captured.since_origin().InMicroseconds();
    return app_us > 0 && clock_ ? guest::media::MapAppTime(*clock_, app_us)
                                : std::nullopt;
  }

  // Sends one submitted slot to the guest. A slot that can't be sent (the
  // stream ended, or no session time) is released at once.
  void SendFrame(scoped_refptr<VideoStreamFront> front,
                 SubmittedVideoFrame frame) {
    const auto credit = frame.slot.credit;
    const auto id = credit.owner.generation;
    const bool display = display_streams_.contains(id);
    const auto session_us = SessionTimeUs(frame.captured);
    auto fd = front->DuplicateHandle(credit);
    std::string payload;
    if (!Sending() || FindVideoFront(id) != front.get() || !session_us ||
        !fd.is_valid() ||
        !PackCameraFrame(
            {credit, frame.slot.format, *session_us, frame.color_space},
            &payload) ||
        !endpoint_.capture_resource(display ? guest::kDisplayFrameOperation
                                            : guest::kCameraFrameOperation,
            std::move(payload), std::move(fd),
            [weak = weak_from_this(), front, credit](ProviderResult result,
                                                     uint64_t, std::string receipt) {
              if (auto self = weak.lock()) {
                self->Post(&Client::OnFrameReceipt, front, credit, result,
                           std::move(receipt));
              } else {
                front->ReleaseSlot(credit);
              }
            })) {
      front->ReleaseSlot(credit);
    }
  }

  // The guest returns the exact credit once it no longer reads the slot.
  // A refusal or cancellation also means the slot isn't read. A frame held
  // past the stream's end is still released into its own front.
  void OnFrameReceipt(scoped_refptr<VideoStreamFront> front,
                      VideoFrameCredit credit, ProviderResult result,
                      std::string receipt) {
    if (result == ProviderResult::kOk && UnpackCameraCredit(receipt) != credit) {
      return;
    }
    front->ReleaseSlot(credit);
  }

  // Clarification 3 for an audio stream: muted writes are dropped and
  // counted here, and the guest mutes the page's track at once.
  bool SetAudioMuted(Owner owner, AudioStreamFront* front, bool mapped,
                     const char* operation, bool muted) {
    std::string payload;
    if (!Sending() || !front || !mapped ||
        !PackCameraMute(owner, muted, &payload)) {
      return false;
    }
    front->SetMuted(muted);
    return endpoint_.call(Feature::kCapture, operation, std::move(payload), {});
  }

  bool SetMicrophoneCatalog(std::vector<MicrophoneDevice> devices) override {
    std::string payload;
    if (!Sending() || !provider_ || !IsValidMicrophoneCatalog(devices) ||
        !PackMicrophoneCatalog(devices, &payload) ||
        !guest::FitsExtensionEnvelope(Feature::kCapture, kMicrophoneCatalog,
                                      payload)) {
      return false;
    }
    // The guest host validates again and replaces its catalog in call order.
    return endpoint_.call(Feature::kCapture, kMicrophoneCatalog,
                          std::move(payload), {});
  }

  bool SetCameraCatalog(std::vector<CameraCatalogEntry> catalog) override {
    std::string payload;
    if (!Sending() || !camera_ || !IsValidCameraCatalog(catalog) ||
        !PackCameraCatalog(catalog, &payload) ||
        !guest::FitsExtensionEnvelope(Feature::kCapture, kCameraCatalog,
                                      payload)) {
      return false;
    }
    // The guest host validates again and replaces its catalog in call order.
    return endpoint_.call(Feature::kCapture, kCameraCatalog, std::move(payload),
                          {});
  }

  bool SetMuted(uint64_t stream_id, bool muted) override {
    if (const auto microphone = microphone_streams_.find(stream_id);
        microphone != microphone_streams_.end()) {
      auto& stream = microphone->second;
      return SetAudioMuted(stream.info.owner, stream.front.get(),
                           stream.ring_mapped, kMicrophoneMute, muted);
    }
    if (const auto display = display_streams_.find(stream_id);
        display != display_streams_.end() &&
        display->second.info.kind == DisplayStreamKind::kAudio) {
      auto& stream = display->second;
      return SetAudioMuted(stream.info.owner, stream.audio_front.get(),
                           stream.ring_mapped, kDisplayMute, muted);
    }
    const auto camera = camera_streams_.find(stream_id);
    const auto display = display_streams_.find(stream_id);
    const bool is_camera = camera != camera_streams_.end();
    const bool started = is_camera ? camera->second.started
                         : display != display_streams_.end() &&
                               display->second.started;
    const auto owner = !started   ? Owner()
                       : is_camera ? camera->second.info.owner
                                   : display->second.info.owner;
    auto* front = FindVideoFront(stream_id);
    std::string payload;
    return Sending() && started && front->SetMuted(muted) &&
           PackCameraMute(owner, muted, &payload) &&
           endpoint_.call(Feature::kCapture, is_camera ? kCameraMute : kDisplayMute,
                          std::move(payload), {});
  }

  void Unbind() override {
    if (!retired_ && !unbinding_.exchange(true)) {
      // The guest's unbind ends its side of the reference.
      DetachReference(/*tell_guest=*/false);
      // Unsent only while the session closes: the view's ending follows.
      SendUnbind();
      EndFronts();
    }
  }

  // ---- The binding's playout reference (v3 section 5, phase 2C). One
  // sealed ring per attachment, sent once; the front fans its writes out to
  // this binding's consumer on this sequence.
  bool SetPlayoutReference(scoped_refptr<PlayoutReferenceFront> front) override {
    if (!Sending() || !clock_) {
      return false;
    }
    if (reference_ && reference_->front == front) {
      return true;
    }
    DetachReference(/*tell_guest=*/true);
    if (!front) {
      return true;
    }
    const uint64_t serial = ++reference_serial_;
    auto ring =
        std::make_unique<GuestMicrophoneRing>(PlayoutReferenceOwner(serial), *clock_);
    std::string payload;
    base::ScopedFD fd;
    if (!ring->Configure(front->channels(), kPlayoutReferenceRingCapacity) ||
        !PackDisplayAudioRing(PlayoutReferenceOwner(serial),
                              {front->channels(), kPlayoutReferenceRingCapacity},
                              &payload) ||
        !(fd = ring->DuplicateRing()).is_valid()) {
      return false;
    }
    const auto consumer = front->Attach(
        runner_,
        base::BindRepeating(&Client::OnReferenceDelivery, weak_from_this(), serial),
        base::BindOnce(&Client::OnReferenceEnded, weak_from_this(), serial));
    if (!consumer) {
      return false;  // The app already released the reference.
    }
    reference_.emplace(ReferenceAttachment{serial, front, consumer, std::move(ring)});
    if (!endpoint_.capture_resource(guest::kPlayoutReferenceRingOperation,
            std::move(payload), std::move(fd),
            [weak = weak_from_this(), serial](ProviderResult status, uint64_t,
                                              std::string) {
              if (auto self = weak.lock()) {
                self->Post(&Client::OnReferenceRing, serial,
                           status == ProviderResult::kOk);
              }
            })) {
      DetachReference(/*tell_guest=*/false);
      return false;
    }
    return true;
  }

  static void OnReferenceDelivery(std::weak_ptr<Client> weak, uint64_t serial,
                                  PlayoutDelivery delivery) {
    if (auto self = weak.lock()) self->DeliverReference(serial, std::move(delivery));
  }
  static void OnReferenceEnded(std::weak_ptr<Client> weak, uint64_t serial) {
    if (auto self = weak.lock()) self->ReferenceEnded(serial);
  }

  ReferenceAttachment* FindReference(uint64_t serial) {
    return reference_ && reference_->serial == serial ? &*reference_ : nullptr;
  }

  // The guest mapped the ring: the consumer can take its slots. A refused
  // ring (no microphone binding in the guest) detaches here only.
  void OnReferenceRing(uint64_t serial, bool mapped) {
    auto* reference = FindReference(serial);
    if (!reference) {
      return;
    }
    if (!mapped) {
      DetachReference(/*tell_guest=*/false);
      return;
    }
    reference->mapped = true;
    reference->front->AddFreeSlots(reference->consumer, reference->ring->FreeSlots());
  }

  // Marks go first, then each packet names its ring credit. Deliveries for a
  // detached attachment are dropped: no write reaches a retired binding.
  void DeliverReference(uint64_t serial, PlayoutDelivery delivery) {
    auto* reference = FindReference(serial);
    if (!Sending() || !reference) {
      return;
    }
    if (delivery.restart) {
      reference->ring->ResetTimeline();
      SendReferenceMark(serial, /*restart=*/true);
    }
    if (delivery.packets.empty()) {
      return;
    }
    if (std::exchange(reference->discontinuity, false) || delivery.discontinuity) {
      reference->ring->ResetTimeline();
      SendReferenceMark(serial, /*restart=*/false);
    }
    for (auto& packet : delivery.packets) {
      const auto credit = reference->ring->Write(std::move(packet));
      if (!credit) {
        reference->discontinuity = true;  // Missed: a gap before the next.
        // No ring slot was committed; return the consumer's reserved credit.
        reference->front->AddFreeSlots(reference->consumer, 1);
        continue;
      }
      std::string payload;
      if (!PackGuestMicrophoneCredit(*credit, &payload)) {
        reference->discontinuity = true;
        continue;
      }
      endpoint_.call(Feature::kCapture, kPlayoutReferencePacket, std::move(payload),
          [weak = weak_from_this(), serial, expected = *credit](
              ProviderResult result, uint64_t, std::string response) {
            if (auto self = weak.lock()) {
              self->Post(&Client::ReleaseReference, serial, expected, result,
                         std::move(response));
            }
          });
    }
  }

  void SendReferenceMark(uint64_t serial, bool restart) {
    std::string payload;
    if (PackPlayoutReferenceMark(serial, restart, &payload)) {
      endpoint_.call(Feature::kCapture, kPlayoutReferenceMark, std::move(payload), {});
    }
  }

  void ReleaseReference(uint64_t serial, GuestMicrophoneCredit expected,
                        ProviderResult result, std::string response) {
    auto* reference = FindReference(serial);
    const auto returned = UnpackGuestMicrophoneCredit(response);
    if (reference && result == ProviderResult::kOk && returned &&
        returned->owner == expected.owner && returned->index == expected.index) {
      const size_t before = reference->ring->FreeSlots();
      reference->ring->Release(*returned);
      if (reference->ring->FreeSlots() > before) {
        reference->front->AddFreeSlots(reference->consumer,
                                       reference->ring->FreeSlots() - before);
      }
    }
  }

  // The app released the reference: the guest goes back to none.
  void ReferenceEnded(uint64_t serial) {
    if (FindReference(serial)) {
      DetachReference(/*tell_guest=*/true);
    }
  }

  // Each attachment ends once: SetPlayoutReference(null or another), the
  // reference's release, Unbind() or the view's end.
  void DetachReference(bool tell_guest) {
    if (!reference_) {
      return;
    }
    auto reference = std::move(*reference_);
    reference_.reset();
    reference.front->Detach(reference.consumer);
    reference.ring->Retire();
    std::string payload;
    if (tell_guest && Sending() &&
        PackPlayoutReferenceDetach(reference.serial, &payload)) {
      endpoint_.call(Feature::kCapture, kPlayoutReferenceDetach, std::move(payload),
                     {});
    }
  }

  // Producers see ENDED from the app's Unbind() on, before the guest's
  // endings reach the provider (v3 section 1, row 6).
  void EndFronts() {
    for (auto& [id, stream] : microphone_streams_) stream.front->End();
    for (auto& [id, stream] : camera_streams_) stream.front->End();
    for (auto& [id, stream] : display_streams_) {
      if (stream.front) stream.front->End();
      if (stream.audio_front) stream.audio_front->End();
    }
  }

  bool RevokeGrants(uint64_t document, uint32_t kinds) override {
    std::string payload;
    return Sending() && PackCaptureRevoke({document, kinds}, &payload) &&
           endpoint_.call(Feature::kCapture, kCaptureRevoke, std::move(payload),
                          {});
  }

  static CaptureEndReason ViewEndReason(guest::ViewEnd end) {
    return end == guest::ViewEnd::kClosed ? CaptureEndReason::kViewClosed
                                          : CaptureEndReason::kDisconnected;
  }

  // The view retired: the session already dropped its sink.
  void OnViewGone(CaptureEndReason reason) {
    DetachReference(/*tell_guest=*/false);
    Released();
    OnRetired(reason);
  }

  void OnRetired(CaptureEndReason reason) {
    // The binding learns the cause before any kind's ending or OnUnbound.
    if (ended_) ended_(reason);
    // 2A (o): without the guest, the app side ends from its own state, with
    // the session's cause (the Note of 2026-12-12). Requests end first.
    while (!device_requests_.empty()) {
      auto request = std::move(device_requests_.begin()->second);
      device_requests_.erase(device_requests_.begin());
      if (auto consent = request.consent.lock()) consent->Cancel();
      request.provider->OnCaptureRequestEnded(
          request.owner.request, CaptureRequestOutcome::kCancelled, reason);
    }
    if (provider_) {
      while (!microphone_streams_.empty()) {
        EndMicrophone(
            std::move(microphone_streams_.extract(microphone_streams_.begin()).mapped()),
            reason);
      }
      if (!std::exchange(microphone_unbound_, true)) KindUnbound(provider_);
    }
    if (camera_) {
      while (!camera_streams_.empty()) {
        EndCamera(std::move(camera_streams_.extract(camera_streams_.begin()).mapped()),
                  reason);
      }
      if (!std::exchange(camera_unbound_, true)) KindUnbound(camera_);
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
      if (!std::exchange(display_unbound_, true)) KindUnbound(display_);
    }
    Ready(false);
  }

  const guest::ExtensionEndpoint endpoint_;
  const scoped_refptr<base::SequencedTaskRunner> runner_;
  const std::shared_ptr<MicrophoneProvider> provider_;
  const std::shared_ptr<CameraProvider> camera_;
  const std::shared_ptr<DisplayProvider> display_;
  const std::function<void(CaptureEndReason)> ended_;
  GuestCaptureReady ready_;
  std::atomic<bool> retired_{false};
  // The app's Unbind() was sent: the binding sends nothing more.
  std::atomic<bool> unbinding_{false};
  // The view's slot was freed (Released); the kinds' OnUnbound calls wait
  // for it.
  bool released_ = false;
  std::vector<std::function<void()>> deferred_unbounds_;
  guest::media::ClockMapping mapping_;
  std::optional<guest::media::ClockSample> clock_;
  struct DeviceRequestState {
    Owner owner;
    std::weak_ptr<DeviceConsent> consent;
    // The provider asked; it gets the request's end.
    raw_ptr<DeviceRequestProvider> provider;
  };
  std::map<uint64_t, DeviceRequestState> device_requests_;
  std::map<uint64_t, MicrophoneStream> microphone_streams_;
  bool microphone_unbound_ = false;
  std::map<uint64_t, CameraStream> camera_streams_;
  bool camera_unbound_ = false;
  std::map<uint64_t, std::pair<Owner, std::weak_ptr<DisplayConsent>>> display_requests_;
  std::map<uint64_t, DisplayStream> display_streams_;
  bool display_unbound_ = false;
  std::optional<ReferenceAttachment> reference_;
  uint64_t reference_serial_ = 0;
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
    std::string payload;
    if (!PackMicrophoneCatalog(providers.microphones, &payload) ||
        !guest::FitsExtensionEnvelope(Feature::kCapture, kMicrophoneCatalog,
                                      payload)) {
      return false;
    }
    catalogs.emplace_back(kMicrophoneCatalog, std::move(payload));
  }
  if (providers.camera) {
    std::string payload;
    if (!IsValidCameraCatalog(providers.cameras) ||
        !PackCameraCatalog(providers.cameras, &payload) ||
        !guest::FitsExtensionEnvelope(Feature::kCapture, kCameraCatalog,
                                      payload)) {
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
                                  std::move(providers.display),
                                  std::move(providers.ended), std::move(ready))
      ->Bind(std::move(catalogs));
}

}  // namespace alloy::capture
