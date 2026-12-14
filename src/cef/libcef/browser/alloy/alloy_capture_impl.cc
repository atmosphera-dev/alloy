// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// The public capture API (include/alloy/alloy_capture.h, v3): thin
// reference-counted objects over the internal capture model. The rules live
// in brave/alloy/guest/capture (public_capture_model, public_capture_types and
// the stream starts and fronts), each with its unit tests; this file only
// holds them, posts effects to a binding's sequence and forwards the
// internal provider calls to the app's provider.

#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/no_destructor.h"
#include "base/numerics/checked_math.h"
#include "base/synchronization/lock.h"
#include "base/task/bind_post_task.h"
#include "brave/alloy/guest/capture/audio_stream_start.h"
#include "brave/alloy/guest/capture/browser_microphone_transport.h"
#include "brave/alloy/guest/capture/camera_broker.h"
#include "brave/alloy/guest/capture/capture_binding_runner.h"
#include "brave/alloy/guest/capture/display_broker.h"
#include "brave/alloy/guest/capture/guest_capture_client.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "brave/alloy/guest/capture/playout_reference.h"
#include "brave/alloy/guest/capture/playout_reference_front.h"
#include "brave/alloy/guest/capture/public_capture_model.h"
#include "brave/alloy/guest/capture/public_capture_types.h"
#include "brave/alloy/guest/capture/video_stream_start.h"
#include "cef/include/alloy/alloy_capture.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef/browser/thread_util.h"
#include "cef/libcef/common/api_version_util.h"
#include "content/browser/alloy_camera_capture.h"
#include "content/browser/alloy_display_capture.h"
#include "content/browser/alloy_microphone_capture.h"
#include "content/public/browser/browser_task_traits.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/web_contents.h"

namespace {

namespace capture = alloy::capture;
using capture::CaptureEndReason;
using capture::kCaptureKindCamera;
using capture::kCaptureKindDisplayAudio;
using capture::kCaptureKindDisplayVideo;
using capture::kCaptureKindMicrophone;

// The internal kinds one binding binds: microphone, camera and display
// (display audio unbinds with display video).
constexpr uint32_t kBoundKinds =
    kCaptureKindMicrophone | kCaptureKindCamera | kCaptureKindDisplayVideo;

std::vector<CefString> ToCefStrings(const std::vector<std::string>& values) {
  return {values.begin(), values.end()};
}

// ---------------------------------------------------------------------------
// Devices and selections.

class DeviceImpl final : public AlloyCaptureDevice {
 public:
  explicit DeviceImpl(capture::PublicDevice device)
      : device_(std::move(device)) {}

  alloy_capture_kind_t GetKind() override {
    base::AutoLock lock(lock_);
    return static_cast<alloy_capture_kind_t>(device_.kind);
  }
  CefString GetId() override {
    base::AutoLock lock(lock_);
    return device_.id;
  }
  CefString GetLabel() override {
    base::AutoLock lock(lock_);
    return device_.label;
  }
  CefString GetGroupId() override {
    base::AutoLock lock(lock_);
    return device_.group_id;
  }
  bool AddAudioFormat(int sample_rate, int channels) override {
    base::AutoLock lock(lock_);
    return !frozen_ &&
           capture::AddPublicAudioFormat(device_, sample_rate, channels);
  }
  bool AddVideoFormat(int width,
                      int height,
                      float frame_rate,
                      alloy_capture_pixel_format_t pixel_format) override {
    const auto format = capture::ToInternalPixelFormat(pixel_format);
    base::AutoLock lock(lock_);
    return format && !frozen_ &&
           capture::AddPublicVideoFormat(
               device_, {{width, height, *format}, frame_rate});
  }

  // v3 section 2, row 3: immutable once passed to SetDevices.
  capture::PublicDevice Freeze() {
    base::AutoLock lock(lock_);
    frozen_ = true;
    return device_;
  }

 private:
  base::Lock lock_;
  capture::PublicDevice device_ GUARDED_BY(lock_);
  bool frozen_ GUARDED_BY(lock_) = false;
  IMPLEMENT_REFCOUNTING(DeviceImpl);
};

class SelectionImpl final : public AlloyCaptureSelection {
 public:
  bool SelectDevice(alloy_capture_kind_t kind,
                    const CefString& device_id) override {
    base::AutoLock lock(lock_);
    return capture::SelectPublicDevice(selection_, kind, device_id.ToString());
  }
  bool SelectDisplay(const CefString& source_id,
                     const CefString& label,
                     alloy_capture_display_surface_t surface,
                     bool with_audio) override {
    const auto internal = capture::ToInternalDisplaySurface(surface);
    if (!internal) {
      return false;
    }
    base::AutoLock lock(lock_);
    return capture::SelectPublicDisplay(
        selection_,
        {{source_id.ToString(), label.ToString(), *internal}, with_audio});
  }

  capture::PublicSelection Get() {
    base::AutoLock lock(lock_);
    return selection_;
  }

 private:
  base::Lock lock_;
  capture::PublicSelection selection_ GUARDED_BY(lock_);
  IMPLEMENT_REFCOUNTING(SelectionImpl);
};

// ---------------------------------------------------------------------------
// Requests. The request holds the app's only strong reference to the
// internal consent: dropping the last app reference to an unanswered request
// denies it (the consent's destructor), as v3 section 3, row 3 says.

class RequestImpl final : public AlloyCaptureRequest {
 public:
  RequestImpl(capture::DeviceRequestInfo info,
              std::shared_ptr<capture::DeviceConsent> consent)
      : device_(std::move(info)), device_consent_(std::move(consent)) {}
  RequestImpl(capture::DisplayRequestInfo info,
              std::shared_ptr<capture::DisplayConsent> consent)
      : display_(std::move(info)), display_consent_(std::move(consent)) {}

  uint64_t GetId() override { return owner().request; }
  uint64_t GetDocumentId() override { return owner().document; }
  CefString GetRequestingOrigin() override {
    return device_ ? device_->origin : display_->origin;
  }
  CefString GetEmbeddingOrigin() override {
    return device_ ? device_->embedding_origin : display_->embedding_origin;
  }
  bool IsMainFrame() override {
    return device_ ? device_->main_frame : display_->main_frame;
  }
  bool HasUserGesture() override {
    return device_ ? device_->user_gesture : display_->user_gesture;
  }
  uint32_t GetKindsMask() override {
    return device_ ? capture::DeviceRequestKinds(*device_)
                   : capture::DisplayRequestKinds(*display_);
  }
  void GetRequestedDeviceIds(alloy_capture_kind_t kind,
                             std::vector<CefString>& device_ids) override {
    device_ids = device_ ? ToCefStrings(capture::RequestedDeviceIds(*device_, kind))
                         : std::vector<CefString>();
  }
  bool IsExact() override {
    return device_ && capture::IsExactDeviceRequest(*device_);
  }
  uint64_t GetCatalogGeneration() override {
    return device_ ? device_->catalog_generation : 0;
  }
  bool IsDisplayAudioRequested() override {
    return display_ && display_->audio_requested;
  }
  alloy_capture_display_surface_t GetPreferredDisplaySurface() override {
    return display_ ? capture::ToPublicDisplaySurface(display_->preferred_surface)
                    : ALLOY_CAPTURE_DISPLAY_SURFACE_NONE;
  }
  bool Allow(CefRefPtr<AlloyCaptureSelection> selection) override {
    if (!selection) {
      return false;
    }
    // The only AlloyCaptureSelection is the library's (source=library).
    const auto chosen = static_cast<SelectionImpl*>(selection.get())->Get();
    if (device_consent_) {
      return !chosen.display && device_consent_->Allow(chosen.devices);
    }
    return chosen.display && chosen.devices == capture::DeviceSelection() &&
           display_consent_->Allow(*chosen.display);
  }
  void Deny() override {
    if (device_consent_) {
      device_consent_->Deny();
    } else {
      display_consent_->Deny();
    }
  }

 private:
  const alloy::guest::Owner& owner() const {
    return device_ ? device_->owner : display_->owner;
  }

  const std::optional<capture::DeviceRequestInfo> device_;
  const std::optional<capture::DisplayRequestInfo> display_;
  const std::shared_ptr<capture::DeviceConsent> device_consent_;
  const std::shared_ptr<capture::DisplayConsent> display_consent_;
  IMPLEMENT_REFCOUNTING(RequestImpl);
};

// ---------------------------------------------------------------------------
// The playout reference (v3 section 5). Its front takes the app's writes
// from any thread and fans them out to its consumers: in regular views, a
// UI-side sink that owns the internal reference feeding the AudioService,
// created the first time a regular binding sets the reference; in guest
// views, each binding's ring (GuestCaptureFeed::SetPlayoutReference).

struct RegularPlayoutSink {
  scoped_refptr<capture::PlayoutReference> reference;
};

// UI only, by reference serial.
std::map<uint64_t, RegularPlayoutSink>& RegularPlayoutSinks() {
  static base::NoDestructor<std::map<uint64_t, RegularPlayoutSink>> sinks;
  return *sinks;
}

void DeliverToRegularSink(uint64_t serial, capture::PlayoutDelivery delivery) {
  CEF_REQUIRE_UIT();
  const auto found = RegularPlayoutSinks().find(serial);
  if (found != RegularPlayoutSinks().end()) {
    found->second.reference->Deliver(std::move(delivery));
  }
}

void EraseRegularSink(uint64_t serial) {
  CEF_REQUIRE_UIT();
  const auto found = RegularPlayoutSinks().find(serial);
  if (found != RegularPlayoutSinks().end()) {
    found->second.reference->End();
    RegularPlayoutSinks().erase(found);
  }
}

class PlayoutReferenceImpl final : public AlloyPlayoutReference {
 public:
  explicit PlayoutReferenceImpl(scoped_refptr<capture::PlayoutReferenceFront> front)
      : front_(std::move(front)) {}

  ~PlayoutReferenceImpl() override {
    front_->End();
    if (sink_created_.load()) {
      CEF_POST_TASK(CEF_UIT, base::BindOnce(&EraseRegularSink, serial_));
    }
  }

  alloy_capture_write_result_t Write(const void* interleaved,
                                     size_t frames,
                                     uint64_t audible_time_us,
                                     uint32_t flags) override {
    const auto audible = capture::AppTimeToTicks(audible_time_us);
    if (!audible) {
      // A time outside the clock's range is INVALID, as a time going back.
      return front_->ended() ? ALLOY_CAPTURE_WRITE_ENDED
                             : ALLOY_CAPTURE_WRITE_INVALID;
    }
    return capture::ToPublicWriteResult(front_->Write(
        static_cast<const float*>(interleaved), frames, *audible, flags));
  }
  void Reset() override { front_->Reset(); }

  const scoped_refptr<capture::PlayoutReferenceFront>& front() const {
    return front_;
  }

  // UI: the internal reference of regular views, created at first use.
  scoped_refptr<capture::PlayoutReference> RegularReference() {
    CEF_REQUIRE_UIT();
    auto& sinks = RegularPlayoutSinks();
    if (const auto found = sinks.find(serial_); found != sinks.end()) {
      return found->second.reference;
    }
    auto reference = capture::PlayoutReference::Create(
        front_->channels(), capture::CreateBrowserPlayoutReferenceTransport());
    const auto consumer =
        reference ? front_->Attach(content::GetUIThreadTaskRunner({}),
                                   base::BindRepeating(&DeliverToRegularSink,
                                                       serial_))
                  : 0;
    if (!consumer) {
      return nullptr;
    }
    reference->ObserveFreed(base::BindRepeating(
        &capture::PlayoutReferenceFront::AddFreeSlots, front_, consumer, 1u));
    front_->AddFreeSlots(consumer, reference->FreeSlots());
    sinks.emplace(serial_, RegularPlayoutSink{reference});
    sink_created_ = true;
    return reference;
  }

 private:
  static uint64_t NextSerial() {
    static std::atomic<uint64_t> next{0};
    return ++next;
  }

  const scoped_refptr<capture::PlayoutReferenceFront> front_;
  const uint64_t serial_ = NextSerial();
  std::atomic<bool> sink_created_{false};
  IMPLEMENT_REFCOUNTING(PlayoutReferenceImpl);
};

// ---------------------------------------------------------------------------
// One binding's backend: the effects the app's calls queue on the binding's
// sequence (regular views: the CEF UI thread and the view's content
// functions; guest views: the binding's own runner and the guest feed).

class Backend : public base::RefCountedThreadSafe<Backend> {
 public:
  virtual void EndStream(uint32_t kind, uint64_t stream_id) = 0;
  virtual void FailStream(uint32_t kind, uint64_t stream_id) = 0;
  virtual void SetMuted(uint32_t kind, uint64_t stream_id, bool muted) = 0;
  // |app_unbound| runs on the sequence first, then the kinds unbind.
  virtual void Unbind(base::OnceClosure app_unbound) = 0;
  virtual void SetMicrophones(std::vector<capture::MicrophoneDevice> devices) = 0;
  virtual void SetCameras(std::vector<capture::CameraCatalogEntry> cameras) = 0;
  virtual void RevokeGrants(uint64_t document, uint32_t kinds) = 0;
  virtual void SetPlayoutReference(CefRefPtr<PlayoutReferenceImpl> reference) = 0;

 protected:
  friend class base::RefCountedThreadSafe<Backend>;
  virtual ~Backend() = default;
};

// ---------------------------------------------------------------------------
// Streams and frames.

// The app's answers to one pending start (clarification 1): Started or Fail
// once; a Fail after a valid Started is the live stream's device error (v3
// section 4, row 2), reported once.
class StreamAnswers {
 public:
  enum class State { kPending, kStarted, kFailed };
  // Records a consumed answer.
  void Answered(State state) {
    base::AutoLock lock(lock_);
    if (state_ == State::kPending) {
      state_ = state;
    }
  }
  // True once for a started stream: the late failure to post.
  bool TakeLateFailure() {
    base::AutoLock lock(lock_);
    return state_ == State::kStarted && !std::exchange(late_failed_, true);
  }

 private:
  base::Lock lock_;
  State state_ GUARDED_BY(lock_) = State::kPending;
  bool late_failed_ GUARDED_BY(lock_) = false;
};

struct StreamIdentity {
  uint32_t kind;
  uint64_t id;
  std::string source;
  uint64_t request;
  uint64_t document;
};

class AudioStreamImpl final : public AlloyCaptureAudioStream {
 public:
  AudioStreamImpl(StreamIdentity identity,
                  int channels,
                  scoped_refptr<capture::AudioStreamStart> start,
                  scoped_refptr<Backend> backend)
      : identity_(std::move(identity)),
        channels_(channels),
        start_(std::move(start)),
        front_(start_->front()),
        backend_(std::move(backend)) {}

  uint64_t GetId() override { return identity_.id; }
  alloy_capture_kind_t GetKind() override {
    return static_cast<alloy_capture_kind_t>(identity_.kind);
  }
  CefString GetSourceId() override { return identity_.source; }
  uint64_t GetRequestId() override { return identity_.request; }
  uint64_t GetDocumentId() override { return identity_.document; }
  int GetChannels() override { return channels_; }
  bool Started(int channels, uint32_t capacity) override {
    if (!start_->Started(channels, capacity)) {
      return false;
    }
    answers_.Answered(StreamAnswers::State::kStarted);
    return true;
  }
  bool Fail(alloy_capture_start_failure_t reason) override {
    const auto failure = capture::ToInternalStartFailure(reason);
    if (!failure) {
      return false;
    }
    if (start_->Fail(*failure)) {
      answers_.Answered(StreamAnswers::State::kFailed);
      return true;
    }
    if (IsEnded() || !answers_.TakeLateFailure()) {
      return false;
    }
    backend_->FailStream(identity_.kind, identity_.id);
    return true;
  }
  alloy_capture_write_result_t Write(const void* interleaved,
                                     size_t frames,
                                     uint64_t first_sample_time_us,
                                     uint32_t frames_lost_before) override {
    if (!front_) {
      return ALLOY_CAPTURE_WRITE_ENDED;
    }
    const auto first = capture::AppTimeToTicks(first_sample_time_us);
    if (!first) {
      return front_->ended() ? ALLOY_CAPTURE_WRITE_ENDED
                             : ALLOY_CAPTURE_WRITE_INVALID;
    }
    return capture::ToPublicWriteResult(
        front_->Write(static_cast<const float*>(interleaved), frames, *first,
                      frames_lost_before));
  }
  void End() override { backend_->EndStream(identity_.kind, identity_.id); }
  void SetMuted(bool muted) override {
    backend_->SetMuted(identity_.kind, identity_.id, muted);
  }
  bool IsEnded() override { return !front_ || front_->ended(); }

 private:
  const StreamIdentity identity_;
  const int channels_;
  const scoped_refptr<capture::AudioStreamStart> start_;
  const scoped_refptr<capture::AudioStreamFront> front_;
  const scoped_refptr<Backend> backend_;
  StreamAnswers answers_;
  IMPLEMENT_REFCOUNTING(AudioStreamImpl);
};

class FrameImpl final : public AlloyCaptureFrame {
 public:
  FrameImpl(scoped_refptr<capture::VideoStreamFront> front,
            capture::VideoFrameSlot slot)
      : front_(std::move(front)),
        slot_(slot),
        layout_(capture::VideoFrameLayout::ForFormat(slot.format)) {}

  ~FrameImpl() override {
    if (!submitted_) {
      front_->Abandon(slot_.credit);  // Returns the slot (v3 section 4, row 5).
    }
  }

  size_t GetPlaneCount() override { return layout_ ? layout_->plane_count : 0; }
  size_t GetPlaneStride(size_t plane) override {
    return layout_ && plane < layout_->plane_count
               ? layout_->planes[plane].stride
               : 0;
  }
  bool WritePlane(size_t plane,
                  const void* data,
                  size_t src_stride,
                  size_t row_bytes,
                  size_t rows) override {
    // The bytes the copy reads: |rows| rows of |row_bytes|, |src_stride| apart.
    base::CheckedNumeric<size_t> extent = 0;
    if (rows) {
      extent = base::CheckedNumeric<size_t>(rows - 1) * src_stride + row_bytes;
    }
    size_t bytes = 0;
    if (!extent.AssignIfValid(&bytes) || (!data && bytes)) {
      return false;
    }
    base::AutoLock lock(lock_);
    return !submitted_ &&
           front_->WritePlane(
               slot_.credit, plane,
               base::span(static_cast<const uint8_t*>(data), bytes), src_stride,
               row_bytes, rows);
  }
  void SetCaptureTimeUs(uint64_t capture_time_us) override {
    base::AutoLock lock(lock_);
    captured_ = capture::AppTimeToTicks(capture_time_us);
    time_set_ = true;
  }
  void SetColorSpace(alloy_capture_color_space_t color_space) override {
    // Unknown values are rejected (v3 section 1, row 7): the frame keeps
    // its color space.
    if (const auto internal = capture::ToInternalColorSpace(color_space)) {
      base::AutoLock lock(lock_);
      color_space_ = *internal;
    }
  }
  alloy_capture_write_result_t Submit() override {
    base::AutoLock lock(lock_);
    if (submitted_) {
      return ALLOY_CAPTURE_WRITE_INVALID;  // Once (v3 section 4, row 5).
    }
    if (time_set_ && !captured_) {
      return front_->ended() ? ALLOY_CAPTURE_WRITE_ENDED
                             : ALLOY_CAPTURE_WRITE_INVALID;
    }
    submitted_ = true;
    return capture::ToPublicWriteResult(front_->Submit(
        slot_.credit, time_set_ ? *captured_ : base::TimeTicks::Now(),
        color_space_));
  }

 private:
  const scoped_refptr<capture::VideoStreamFront> front_;
  const capture::VideoFrameSlot slot_;
  const std::optional<capture::VideoFrameLayout> layout_;
  base::Lock lock_;
  bool submitted_ GUARDED_BY(lock_) = false;
  bool time_set_ GUARDED_BY(lock_) = false;
  std::optional<base::TimeTicks> captured_ GUARDED_BY(lock_);
  capture::VideoColorSpace color_space_ GUARDED_BY(lock_) =
      capture::VideoColorSpace::kBt709Limited;
  IMPLEMENT_REFCOUNTING(FrameImpl);
};

class VideoStreamImpl final : public AlloyCaptureVideoStream {
 public:
  VideoStreamImpl(StreamIdentity identity,
                  std::optional<capture::VideoStreamFormat> requested,
                  scoped_refptr<capture::VideoStreamStart> start,
                  scoped_refptr<Backend> backend)
      : identity_(std::move(identity)),
        requested_(requested),
        start_(std::move(start)),
        front_(start_->front()),
        backend_(std::move(backend)) {}

  uint64_t GetId() override { return identity_.id; }
  alloy_capture_kind_t GetKind() override {
    return static_cast<alloy_capture_kind_t>(identity_.kind);
  }
  CefString GetSourceId() override { return identity_.source; }
  uint64_t GetRequestId() override { return identity_.request; }
  uint64_t GetDocumentId() override { return identity_.document; }
  int GetWidth() override { return requested_ ? requested_->frame.width : 0; }
  int GetHeight() override { return requested_ ? requested_->frame.height : 0; }
  float GetFrameRate() override {
    return requested_ ? requested_->frame_rate : 0;
  }
  alloy_capture_pixel_format_t GetPixelFormat() override {
    return capture::ToPublicPixelFormat(
        requested_ ? std::optional(requested_->frame.pixel_format)
                   : std::nullopt);
  }
  bool Started(int width,
               int height,
               float frame_rate,
               alloy_capture_pixel_format_t pixel_format,
               uint32_t capacity) override {
    const auto format = capture::ToInternalPixelFormat(pixel_format);
    if (!format ||
        !start_->Started({{width, height, *format}, frame_rate}, capacity)) {
      return false;
    }
    answers_.Answered(StreamAnswers::State::kStarted);
    return true;
  }
  bool Fail(alloy_capture_start_failure_t reason) override {
    const auto failure = capture::ToInternalStartFailure(reason);
    if (!failure) {
      return false;
    }
    if (start_->Fail(*failure)) {
      answers_.Answered(StreamAnswers::State::kFailed);
      return true;
    }
    if (IsEnded() || !answers_.TakeLateFailure()) {
      return false;
    }
    backend_->FailStream(identity_.kind, identity_.id);
    return true;
  }
  CefRefPtr<AlloyCaptureFrame> AcquireFrame(
      int width,
      int height,
      alloy_capture_pixel_format_t pixel_format) override {
    const auto format = capture::ToInternalPixelFormat(pixel_format);
    if (!front_ || !format) {
      return nullptr;
    }
    const auto slot = front_->Acquire({width, height, *format});
    return slot ? new FrameImpl(front_, *slot) : nullptr;
  }
  void End() override { backend_->EndStream(identity_.kind, identity_.id); }
  void SetMuted(bool muted) override {
    backend_->SetMuted(identity_.kind, identity_.id, muted);
  }
  bool IsEnded() override { return !front_ || front_->ended(); }

 private:
  const StreamIdentity identity_;
  const std::optional<capture::VideoStreamFormat> requested_;
  const scoped_refptr<capture::VideoStreamStart> start_;
  const scoped_refptr<capture::VideoStreamFront> front_;
  const scoped_refptr<Backend> backend_;
  StreamAnswers answers_;
  IMPLEMENT_REFCOUNTING(VideoStreamImpl);
};

// ---------------------------------------------------------------------------
// One binding's provider side, on the binding's sequence: it forwards the
// internal kinds' calls to the app's provider, and runs the final
// OnUnbound once every kind unbound (UnboundGate), then releases the
// provider and the binding's resources.

class BindingCore : public base::RefCountedThreadSafe<BindingCore> {
 public:
  BindingCore(CefRefPtr<AlloyCaptureProvider> provider,
              scoped_refptr<Backend> backend,
              base::OnceClosure released)
      : provider_(std::move(provider)),
        backend_(std::move(backend)),
        released_(std::move(released)) {}

  Backend& backend() const { return *backend_; }
  // Any thread: the final OnUnbound ran (or is running); the binding's
  // later calls do nothing (Clarification 8).
  bool ended() const { return ended_.load(); }

  void DeviceRequest(const capture::DeviceRequestInfo& info,
                     std::shared_ptr<capture::DeviceConsent> consent) {
    if (provider_) {
      provider_->OnCaptureRequest(new RequestImpl(info, std::move(consent)));
    }  // Else the dropped consent denies.
  }
  void DisplayRequest(const capture::DisplayRequestInfo& info,
                      std::shared_ptr<capture::DisplayConsent> consent) {
    if (provider_) {
      provider_->OnCaptureRequest(new RequestImpl(info, std::move(consent)));
    }
  }
  void RequestEnded(uint64_t request_id,
                    capture::CaptureRequestOutcome outcome,
                    CaptureEndReason cancel_reason) {
    if (provider_) {
      provider_->OnCaptureRequestEnded(
          request_id, capture::ToPublicRequestOutcome(outcome),
          capture::ToPublicCancelReason(outcome, cancel_reason));
    }
  }
  void AudioStart(StreamIdentity identity,
                  int channels,
                  scoped_refptr<capture::AudioStreamStart> start) {
    if (!provider_) {
      start->Fail(capture::CaptureStartFailure::kError);
      return;
    }
    provider_->OnAudioStreamStart(new AudioStreamImpl(
        std::move(identity), channels, std::move(start), backend_));
  }
  void VideoStart(StreamIdentity identity,
                  std::optional<capture::VideoStreamFormat> requested,
                  scoped_refptr<capture::VideoStreamStart> start) {
    if (!provider_) {
      start->Fail(capture::CaptureStartFailure::kError);
      return;
    }
    provider_->OnVideoStreamStart(new VideoStreamImpl(
        std::move(identity), requested, std::move(start), backend_));
  }
  void RefreshRequested(uint64_t stream_id) {
    if (provider_) {
      provider_->OnRefreshRequested(stream_id);
    }
  }
  void StreamEnded(uint64_t stream_id, CaptureEndReason reason) {
    if (provider_) {
      provider_->OnStreamEnded(stream_id, capture::ToPublicEndReason(reason));
    }
  }

  // The ending's reason and the kinds' internal OnUnbound calls.
  void AppUnbound() {
    gate_.AppUnbound();
    MaybeUnbound();
  }
  void ViewEnded(CaptureEndReason reason) {
    gate_.ViewEnded(reason);
    MaybeUnbound();
  }
  void KindUnbound(uint32_t kind) {
    gate_.KindUnbound(kind);
    MaybeUnbound();
  }

 private:
  friend class base::RefCountedThreadSafe<BindingCore>;
  ~BindingCore() = default;

  void MaybeUnbound() {
    if (const auto reason = gate_.Take()) {
      // Last (v3 section 1, row 4); then Alloy releases the provider.
      ended_.store(true);
      auto provider = std::move(provider_);
      provider->OnUnbound(capture::ToPublicEndReason(*reason));
      if (released_) {
        std::move(released_).Run();
      }
    }
  }

  CefRefPtr<AlloyCaptureProvider> provider_;
  const scoped_refptr<Backend> backend_;
  base::OnceClosure released_;
  capture::UnboundGate gate_{kBoundKinds};
  std::atomic<bool> ended_{false};
};

// The internal providers of one binding, one per kind (each kind reports its
// own OnUnbound), all forwarding to the binding's core.
class MicrophoneAdapter final : public capture::MicrophoneProvider {
 public:
  explicit MicrophoneAdapter(scoped_refptr<BindingCore> core)
      : core_(std::move(core)) {}
  void OnCaptureRequest(const capture::DeviceRequestInfo& info,
                        std::shared_ptr<capture::DeviceConsent> consent) override {
    core_->DeviceRequest(info, std::move(consent));
  }
  void OnCaptureRequestEnded(uint64_t request_id,
                             capture::CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    core_->RequestEnded(request_id, outcome, reason);
  }
  void OnAudioStreamStart(const capture::MicrophoneStreamInfo& info,
                          scoped_refptr<capture::AudioStreamStart> start) override {
    core_->AudioStart({kCaptureKindMicrophone, info.owner.generation,
                       info.device, info.request_id, info.owner.document},
                      info.channels, std::move(start));
  }
  void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) override {
    core_->StreamEnded(stream_id, reason);
  }
  void OnUnbound() override { core_->KindUnbound(kCaptureKindMicrophone); }

 private:
  const scoped_refptr<BindingCore> core_;
};

class CameraAdapter final : public capture::CameraProvider {
 public:
  explicit CameraAdapter(scoped_refptr<BindingCore> core)
      : core_(std::move(core)) {}
  void OnCaptureRequest(const capture::DeviceRequestInfo& info,
                        std::shared_ptr<capture::DeviceConsent> consent) override {
    core_->DeviceRequest(info, std::move(consent));
  }
  void OnCaptureRequestEnded(uint64_t request_id,
                             capture::CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    core_->RequestEnded(request_id, outcome, reason);
  }
  void OnStreamStart(const capture::CameraStreamInfo& info,
                     scoped_refptr<capture::VideoStreamStart> start) override {
    core_->VideoStart({kCaptureKindCamera, info.owner.generation, info.device,
                       info.request_id, info.owner.document},
                      info.requested_format, std::move(start));
  }
  void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) override {
    core_->StreamEnded(stream_id, reason);
  }
  void OnUnbound() override { core_->KindUnbound(kCaptureKindCamera); }

 private:
  const scoped_refptr<BindingCore> core_;
};

class DisplayAdapter final : public capture::DisplayProvider {
 public:
  explicit DisplayAdapter(scoped_refptr<BindingCore> core)
      : core_(std::move(core)) {}
  void OnCaptureRequest(const capture::DisplayRequestInfo& info,
                        std::shared_ptr<capture::DisplayConsent> consent) override {
    core_->DisplayRequest(info, std::move(consent));
  }
  void OnCaptureRequestEnded(uint64_t request_id,
                             capture::CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    core_->RequestEnded(request_id, outcome, reason);
  }
  void OnVideoStreamStart(const capture::DisplayStreamInfo& info,
                          scoped_refptr<capture::VideoStreamStart> start) override {
    core_->VideoStart(Identity(info), std::nullopt, std::move(start));
  }
  void OnAudioStreamStart(const capture::DisplayStreamInfo& info,
                          scoped_refptr<capture::AudioStreamStart> start) override {
    // Display audio has no requested channel count; Started takes 1 or 2.
    core_->AudioStart(Identity(info), 0, std::move(start));
  }
  void OnRefreshRequested(uint64_t stream_id) override {
    core_->RefreshRequested(stream_id);
  }
  void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) override {
    core_->StreamEnded(stream_id, reason);
  }
  void OnUnbound() override { core_->KindUnbound(kCaptureKindDisplayVideo); }

 private:
  static StreamIdentity Identity(const capture::DisplayStreamInfo& info) {
    return {capture::DisplayCaptureKind(info.kind), info.owner.generation,
            info.source.id, info.request_id, info.owner.document};
  }

  const scoped_refptr<BindingCore> core_;
};

// ---------------------------------------------------------------------------
// Regular views: the binding's sequence is the CEF UI thread. The view's
// UI-side state lives in a UI-only map by binding serial, so a stale call of
// an ended binding can't reach a later binding of the same view.

struct RegularState {
  base::WeakPtr<content::WebContents> view;
  capture::MicrophoneBroker::Binding microphone;
  base::CallbackListSubscription view_closed;
};

std::map<uint64_t, RegularState>& RegularStates() {
  static base::NoDestructor<std::map<uint64_t, RegularState>> states;
  return *states;
}

capture::CaptureBindingRegistry& RegularRegistry() {
  static base::NoDestructor<capture::CaptureBindingRegistry> registry;
  return *registry;
}

class RegularBackend final : public Backend {
 public:
  explicit RegularBackend(int browser_id) : browser_id_(browser_id) {}

  // UI, first: binds every kind of the view; a view that's gone ends the
  // binding VIEW_CLOSED at once.
  void Bind(scoped_refptr<BindingCore> core) {
    CEF_REQUIRE_UIT();
    auto browser = CefBrowserHostBase::GetBrowserForBrowserId(browser_id_);
    auto* view = browser ? browser->GetWebContents() : nullptr;
    auto microphone =
        view ? content::GetOrCreateAlloyMicrophoneBroker(*view) : nullptr;
    if (!microphone) {
      core->ViewEnded(CaptureEndReason::kViewClosed);
      for (const uint32_t kind :
           {kCaptureKindMicrophone, kCaptureKindCamera, kCaptureKindDisplayVideo}) {
        core->KindUnbound(kind);
      }
      return;
    }
    auto& state = RegularStates()[serial_];
    state.view = view->GetWeakPtr();
    state.view_closed =
        content::GetOrCreateAlloyCaptureViewOwner(*view)->ObserveViewClosed(
            base::BindRepeating(&BindingCore::ViewEnded, core,
                                CaptureEndReason::kViewClosed));
    state.microphone =
        microphone->Bind(std::make_shared<MicrophoneAdapter>(core));
    if (!content::BindAlloyCamera(*view, std::make_shared<CameraAdapter>(core),
                                  {})) {
      core->KindUnbound(kCaptureKindCamera);
    }
    if (!content::BindAlloyDisplay(*view,
                                   std::make_shared<DisplayAdapter>(core))) {
      core->KindUnbound(kCaptureKindDisplayVideo);
    }
  }

  // UI, after the final OnUnbound: the view can be bound again.
  base::OnceClosure Released() {
    return base::BindOnce(
        [](uint64_t serial, int browser_id) {
          RegularStates().erase(serial);
          RegularRegistry().Release(browser_id);
        },
        serial_, browser_id_);
  }

  void EndStream(uint32_t kind, uint64_t stream_id) override {
    Post(base::BindOnce(
        [](uint32_t kind, uint64_t id, RegularState& state) {
          auto& view = *state.view;
          if (kind == kCaptureKindMicrophone) {
            content::EndAlloyMicrophoneStream(view, id);
          } else if (kind == kCaptureKindCamera) {
            content::EndAlloyCameraStream(view, id);
          } else {
            content::EndAlloyDisplayStream(view, id);
          }
        },
        kind, stream_id));
  }
  void FailStream(uint32_t kind, uint64_t stream_id) override {
    Post(base::BindOnce(
        [](uint32_t kind, uint64_t id, RegularState& state) {
          auto& view = *state.view;
          if (kind == kCaptureKindMicrophone) {
            content::FailAlloyMicrophoneStream(view, id);
          } else if (kind == kCaptureKindCamera) {
            content::FailAlloyCameraStream(view, id);
          } else {
            content::FailAlloyDisplayStream(view, id);
          }
        },
        kind, stream_id));
  }
  void SetMuted(uint32_t kind, uint64_t stream_id, bool muted) override {
    Post(base::BindOnce(
        [](uint32_t kind, uint64_t id, bool muted, RegularState& state) {
          auto& view = *state.view;
          if (kind == kCaptureKindMicrophone) {
            content::SetAlloyMicrophoneMuted(view, id, muted);
          } else if (kind == kCaptureKindCamera) {
            content::SetAlloyCameraMuted(view, id, muted);
          } else {
            content::SetAlloyDisplayMuted(view, id, muted);
          }
        },
        kind, stream_id, muted));
  }
  void Unbind(base::OnceClosure app_unbound) override {
    CEF_POST_TASK(
        CEF_UIT,
        base::BindOnce(
            [](uint64_t serial, base::OnceClosure app_unbound) {
              std::move(app_unbound).Run();
              const auto found = RegularStates().find(serial);
              if (found != RegularStates().end() && found->second.view) {
                content::UnbindAlloyCapture(*found->second.view,
                                            found->second.microphone);
              }
            },
            serial_, std::move(app_unbound)));
  }
  void SetMicrophones(std::vector<capture::MicrophoneDevice> devices) override {
    Post(base::BindOnce(
        [](std::vector<capture::MicrophoneDevice> devices, RegularState& state) {
          if (auto broker =
                  content::GetOrCreateAlloyMicrophoneBroker(*state.view)) {
            broker->SetCatalog(state.microphone, std::move(devices));
          }
        },
        std::move(devices)));
  }
  void SetCameras(std::vector<capture::CameraCatalogEntry> cameras) override {
    Post(base::BindOnce(
        [](std::vector<capture::CameraCatalogEntry> cameras,
           RegularState& state) {
          content::SetAlloyCameraCatalog(*state.view, std::move(cameras));
        },
        std::move(cameras)));
  }
  void RevokeGrants(uint64_t document, uint32_t kinds) override {
    Post(base::BindOnce(
        [](uint64_t document, uint32_t kinds, RegularState& state) {
          content::RevokeAlloyCaptureGrants(*state.view, state.microphone,
                                            document, kinds);
        },
        document, kinds));
  }
  void SetPlayoutReference(CefRefPtr<PlayoutReferenceImpl> reference) override {
    Post(base::BindOnce(
        [](CefRefPtr<PlayoutReferenceImpl> reference, RegularState& state) {
          auto broker = content::GetOrCreateAlloyMicrophoneBroker(*state.view);
          if (broker) {
            broker->SetPlayoutReference(
                state.microphone,
                reference ? reference->RegularReference() : nullptr);
          }
        },
        std::move(reference)));
  }

 private:
  ~RegularBackend() override = default;

  // Runs |effect| on UI with the binding's live view; dropped otherwise.
  void Post(base::OnceCallback<void(RegularState&)> effect) {
    CEF_POST_TASK(
        CEF_UIT,
        base::BindOnce(
            [](uint64_t serial, base::OnceCallback<void(RegularState&)> effect) {
              const auto found = RegularStates().find(serial);
              if (found != RegularStates().end() && found->second.view) {
                std::move(effect).Run(found->second);
              }
            },
            serial_, std::move(effect)));
  }

  static uint64_t NextSerial() {
    static std::atomic<uint64_t> next{0};
    return ++next;
  }

  const int browser_id_;
  const uint64_t serial_ = NextSerial();
};

// ---------------------------------------------------------------------------
// Guest views: the binding's sequence is its own runner (no CefInitialize),
// and its effects go to the guest feed once the guest accepted the binding.

class GuestBackend final : public Backend {
 public:
  explicit GuestBackend(scoped_refptr<capture::CaptureBindingRunner> runner)
      : runner_(std::move(runner)) {}

  capture::CaptureBindingRunner& runner() const { return *runner_; }

  // The runner: the guest's answer to the bind.
  void Ready(std::shared_ptr<capture::GuestCaptureFeed> feed) {
    queue_.Ready(std::move(feed));
  }

  void EndStream(uint32_t, uint64_t stream_id) override {
    Run(base::BindOnce(
        [](uint64_t id, capture::GuestCaptureFeed& feed) { feed.EndStream(id); },
        stream_id));
  }
  void FailStream(uint32_t, uint64_t stream_id) override {
    Run(base::BindOnce(
        [](uint64_t id, capture::GuestCaptureFeed& feed) { feed.FailStream(id); },
        stream_id));
  }
  void SetMuted(uint32_t, uint64_t stream_id, bool muted) override {
    Run(base::BindOnce(
        [](uint64_t id, bool muted, capture::GuestCaptureFeed& feed) {
          feed.SetMuted(id, muted);
        },
        stream_id, muted));
  }
  void Unbind(base::OnceClosure app_unbound) override {
    runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](scoped_refptr<GuestBackend> self, base::OnceClosure app_unbound) {
              std::move(app_unbound).Run();
              self->queue_.Run(base::BindOnce(
                  [](capture::GuestCaptureFeed& feed) { feed.Unbind(); }));
            },
            base::WrapRefCounted(this), std::move(app_unbound)));
  }
  void SetMicrophones(std::vector<capture::MicrophoneDevice> devices) override {
    Run(base::BindOnce(
        [](std::vector<capture::MicrophoneDevice> devices,
           capture::GuestCaptureFeed& feed) {
          feed.SetMicrophoneCatalog(std::move(devices));
        },
        std::move(devices)));
  }
  void SetCameras(std::vector<capture::CameraCatalogEntry> cameras) override {
    Run(base::BindOnce(
        [](std::vector<capture::CameraCatalogEntry> cameras,
           capture::GuestCaptureFeed& feed) {
          feed.SetCameraCatalog(std::move(cameras));
        },
        std::move(cameras)));
  }
  void RevokeGrants(uint64_t document, uint32_t kinds) override {
    Run(base::BindOnce(
        [](uint64_t document, uint32_t kinds, capture::GuestCaptureFeed& feed) {
          feed.RevokeGrants(document, kinds);
        },
        document, kinds));
  }
  void SetPlayoutReference(CefRefPtr<PlayoutReferenceImpl> reference) override {
    // The binding holds the front only: the app's release of the reference
    // ends it, and its ring detaches (v3 section 5).
    Run(base::BindOnce(
        [](scoped_refptr<capture::PlayoutReferenceFront> front,
           capture::GuestCaptureFeed& feed) {
          feed.SetPlayoutReference(std::move(front));
        },
        reference ? reference->front()
                  : scoped_refptr<capture::PlayoutReferenceFront>()));
  }

 private:
  ~GuestBackend() override = default;

  void Run(capture::GuestFeedQueue::Operation operation) {
    runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](scoped_refptr<GuestBackend> self,
               capture::GuestFeedQueue::Operation operation) {
              self->queue_.Run(std::move(operation));
            },
            base::WrapRefCounted(this), std::move(operation)));
  }

  const scoped_refptr<capture::CaptureBindingRunner> runner_;
  // The runner only.
  capture::GuestFeedQueue queue_;
};

// ---------------------------------------------------------------------------
// The binding the app holds. Its calls validate synchronously and queue
// their effects on the binding's sequence.

class BindingImpl final : public AlloyCaptureBinding {
 public:
  explicit BindingImpl(scoped_refptr<BindingCore> core)
      : core_(std::move(core)) {}

  void Unbind() override {
    if (!unbound_.exchange(true) && !core_->ended()) {
      core_->backend().Unbind(base::BindOnce(&BindingCore::AppUnbound, core_));
    }
  }
  bool SetDevices(
      alloy_capture_kind_t kind,
      const std::vector<CefRefPtr<AlloyCaptureDevice>>& devices) override {
    if (!Live()) {
      return false;
    }
    std::vector<capture::PublicDevice> frozen;
    for (const auto& device : devices) {
      if (!device) {
        return false;
      }
      // The only AlloyCaptureDevice is the library's (source=library).
      frozen.push_back(static_cast<DeviceImpl*>(device.get())->Freeze());
    }
    if (kind == ALLOY_CAPTURE_KIND_MICROPHONE) {
      auto catalog = capture::ToMicrophoneCatalog(frozen);
      if (!catalog) {
        return false;
      }
      core_->backend().SetMicrophones(std::move(*catalog));
      return true;
    }
    if (kind == ALLOY_CAPTURE_KIND_CAMERA) {
      auto catalog = capture::ToCameraCatalog(frozen);
      if (!catalog) {
        return false;
      }
      core_->backend().SetCameras(std::move(*catalog));
      return true;
    }
    return false;
  }
  void RevokeGrants(uint64_t document_id, uint32_t kinds_mask) override {
    if (Live() && capture::IsValidCaptureKinds(kinds_mask)) {
      core_->backend().RevokeGrants(document_id, kinds_mask);
    }
  }
  void SetPlayoutReference(CefRefPtr<AlloyPlayoutReference> reference) override {
    if (Live()) {
      // The only AlloyPlayoutReference is the library's (source=library).
      core_->backend().SetPlayoutReference(
          static_cast<PlayoutReferenceImpl*>(reference.get()));
    }
  }

 private:
  // Neither the app's Unbind() nor the binding's final OnUnbound yet.
  bool Live() const { return !unbound_.load() && !core_->ended(); }

  const scoped_refptr<BindingCore> core_;
  std::atomic<bool> unbound_{false};
  IMPLEMENT_REFCOUNTING(BindingImpl);
};

}  // namespace

CefRefPtr<AlloyCaptureBinding> AlloyCaptureBindBrowser(
    CefRefPtr<CefBrowser> browser,
    CefRefPtr<AlloyCaptureProvider> provider) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!browser || !provider || !browser->IsValid()) {
    return nullptr;
  }
  const int browser_id = browser->GetIdentifier();
  if (!RegularRegistry().Claim(browser_id)) {
    return nullptr;  // Already bound.
  }
  auto backend = base::MakeRefCounted<RegularBackend>(browser_id);
  auto core = base::MakeRefCounted<BindingCore>(std::move(provider), backend,
                                                backend->Released());
  CEF_POST_TASK(CEF_UIT, base::BindOnce(&RegularBackend::Bind, backend, core));
  return new BindingImpl(std::move(core));
}

CefRefPtr<AlloyCaptureBinding> AlloyCaptureBindGuestView(
    CefRefPtr<AlloyGuestView> view,
    CefRefPtr<AlloyCaptureProvider> provider) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!view || !provider) {
    return nullptr;
  }
  auto runner = capture::CaptureBindingRunner::Start("AlloyCapture");
  auto backend = base::MakeRefCounted<GuestBackend>(runner);
  auto core = base::MakeRefCounted<BindingCore>(
      std::move(provider), backend,
      base::BindOnce(&capture::CaptureBindingRunner::Quit, runner));
  capture::GuestCaptureProviders providers;
  providers.microphone = std::make_shared<MicrophoneAdapter>(core);
  providers.camera = std::make_shared<CameraAdapter>(core);
  providers.display = std::make_shared<DisplayAdapter>(core);
  providers.ended = [core](CaptureEndReason reason) { core->ViewEnded(reason); };
  // The only AlloyGuestView is the library's (source=library).
  if (!capture::BindGuestViewCapture(
          view.get(), runner, std::move(providers),
          [backend](bool ok, std::shared_ptr<capture::GuestCaptureFeed> feed) {
            backend->Ready(ok ? std::move(feed) : nullptr);
          })) {
    runner->Quit();
    return nullptr;
  }
  return new BindingImpl(std::move(core));
}

CefRefPtr<AlloyCaptureDevice> AlloyCreateCaptureDevice(
    alloy_capture_kind_t kind,
    const CefString& id,
    const CefString& label,
    const CefString& group_id) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto device = capture::MakePublicDevice(kind, id.ToString(), label.ToString(),
                                          group_id.ToString());
  return device ? new DeviceImpl(std::move(*device)) : nullptr;
}

CefRefPtr<AlloyCaptureSelection> AlloyCreateCaptureSelection() {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  return new SelectionImpl();
}

CefRefPtr<AlloyPlayoutReference> AlloyCreatePlayoutReference(int sample_rate,
                                                             int channels) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto front = capture::PlayoutReferenceFront::Create(sample_rate, channels);
  return front ? new PlayoutReferenceImpl(std::move(front)) : nullptr;
}
