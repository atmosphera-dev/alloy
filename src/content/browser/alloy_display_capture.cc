// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/alloy_display_capture.h"

#include <map>
#include <optional>
#include <utility>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/raw_ptr.h"
#include "base/no_destructor.h"
#include "base/supports_user_data.h"
#include "base/synchronization/lock.h"
#include "base/task/bind_post_task.h"
#include "base/task/sequenced_task_runner.h"
#include "brave/alloy/guest/capture/browser_microphone_transport.h"
#include "brave/alloy/guest/capture/camera_catalog.h"
#include "brave/alloy/guest/capture/video_frame_pool.h"
#include "content/browser/alloy_microphone_capture.h"
#include "content/public/browser/alloy_document_state.h"
#include "content/public/browser/browser_task_traits.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/media_stream_request.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "media/capture/video/video_capture_device.h"
#include "third_party/blink/public/mojom/mediastream/media_stream.mojom.h"
#include "ui/gfx/color_space.h"
#include "url/origin.h"

namespace content {
namespace {
using alloy::capture::CaptureEndReason;
using alloy::capture::CaptureStartFailure;
using alloy::capture::DisplayBroker;
using alloy::capture::DisplayProvider;
using alloy::capture::DisplayRequestInfo;
using alloy::capture::DisplayStreamInfo;
using alloy::capture::DisplaySurface;
using alloy::capture::DisplayTransport;
using alloy::capture::VideoFrameCredit;
using alloy::capture::VideoFrameFormat;
using alloy::capture::VideoFrameLayout;
using alloy::capture::SubmittedVideoFrame;
using alloy::capture::VideoStreamFront;
using alloy::capture::VideoStartSettings;

class AlloyDisplayDevice;

// Shared by one stream's UI endpoint and its launched device. Device work is
// posted to the device's own sequence, in submission order, so frames and
// mute changes reach Chromium's receiver in the order the app produced them.
class DisplayFeed : public base::RefCountedThreadSafe<DisplayFeed> {
 public:
  using DeviceTask = base::OnceCallback<void(AlloyDisplayDevice&)>;

  explicit DisplayFeed(base::RepeatingClosure refresh_on_ui)
      : ui_(GetUIThreadTaskRunner({})),
        refresh_on_ui_(std::move(refresh_on_ui)) {}

  // Device sequence.
  void Attach(base::WeakPtr<AlloyDisplayDevice> device) {
    base::AutoLock lock(lock_);
    device_runner_ = base::SequencedTaskRunner::GetCurrentDefault();
    device_ = std::move(device);
  }
  void Detach() {
    base::AutoLock lock(lock_);
    device_runner_.reset();
    device_.reset();
  }
  void RequestRefresh() { ui_->PostTask(FROM_HERE, refresh_on_ui_); }

  // UI. False, and |task| is dropped, before launch or after the end.
  bool Post(DeviceTask task);
  // UI. The stream ended: the launched device reports the source as gone,
  // so the page's track ends, and nothing else is delivered.
  void End();

 private:
  friend class base::RefCountedThreadSafe<DisplayFeed>;
  ~DisplayFeed() = default;

  const scoped_refptr<base::SequencedTaskRunner> ui_;
  const base::RepeatingClosure refresh_on_ui_;
  base::Lock lock_;
  scoped_refptr<base::SequencedTaskRunner> device_runner_ GUARDED_BY(lock_);
  base::WeakPtr<AlloyDisplayDevice> device_ GUARDED_BY(lock_);
  bool ended_ GUARDED_BY(lock_) = false;
};

// The app-backed media::VideoCaptureDevice behind one admitted display
// stream. It never touches a screen, a portal or a desktop capturer.
class AlloyDisplayDevice final : public media::VideoCaptureDevice {
 public:
  explicit AlloyDisplayDevice(scoped_refptr<DisplayFeed> feed)
      : feed_(std::move(feed)) {}
  ~AlloyDisplayDevice() override { feed_->Detach(); }

  void AllocateAndStart(const media::VideoCaptureParams& params,
                        std::unique_ptr<Client> client) override {
    client_ = std::move(client);
    client_->OnStarted();
    feed_->Attach(weak_factory_.GetWeakPtr());
  }

  void StopAndDeAllocate() override {
    feed_->Detach();
    weak_factory_.InvalidateWeakPtrs();
    client_.reset();
  }

  void RequestRefreshFrame() override { feed_->RequestRefresh(); }

  void InvalidateBuffers() override {
    if (client_) {
      client_->InvalidateBuffers();
    }
  }

  void Frame(base::span<const uint8_t> bytes,
             const media::VideoCaptureFormat& format,
             const gfx::ColorSpace& color_space,
             base::TimeTicks captured,
             base::TimeDelta timestamp) {
    if (client_) {
      client_->OnIncomingCapturedData(bytes, format, color_space,
                                      /*clockwise_rotation=*/0,
                                      /*flip_y=*/false, captured, timestamp,
                                      std::nullopt, std::nullopt);
    }
  }

  void Muted(bool muted) {
    if (client_) {
      client_->OnAlloyCaptureMuted(muted);
    }
  }

  void Ended() {
    if (client_) {
      client_->OnError(
          media::VideoCaptureError::kVideoCaptureManagerDeviceConnectionLost,
          FROM_HERE, "Alloy display stream ended");
    }
  }

 private:
  const scoped_refptr<DisplayFeed> feed_;
  std::unique_ptr<Client> client_;
  base::WeakPtrFactory<AlloyDisplayDevice> weak_factory_{this};
};

bool DisplayFeed::Post(DeviceTask task) {
  base::AutoLock lock(lock_);
  if (ended_ || !device_runner_) {
    return false;
  }
  return device_runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](base::WeakPtr<AlloyDisplayDevice> device, DeviceTask task) {
            if (device) {
              std::move(task).Run(*device);
            }
          },
          device_, std::move(task)));
}

void DisplayFeed::End() {
  {
    base::AutoLock lock(lock_);
    if (ended_) {
      return;
    }
  }
  Post(base::BindOnce([](AlloyDisplayDevice& device) { device.Ended(); }));
  base::AutoLock lock(lock_);
  ended_ = true;
}

// Endpoint ID -> feed, until the in-process launcher takes it (once) or the
// stream retires.
class DisplayDeviceRegistry {
 public:
  void Add(const std::string& id, scoped_refptr<DisplayFeed> feed) {
    base::AutoLock lock(lock_);
    feeds_.insert_or_assign(id, std::move(feed));
  }
  scoped_refptr<DisplayFeed> Take(const std::string& id) {
    base::AutoLock lock(lock_);
    auto node = feeds_.extract(id);
    return node.empty() ? nullptr : std::move(node.mapped());
  }

 private:
  base::Lock lock_;
  std::map<std::string, scoped_refptr<DisplayFeed>> feeds_ GUARDED_BY(lock_);
};

DisplayDeviceRegistry& Registry() {
  static base::NoDestructor<DisplayDeviceRegistry> registry;
  return *registry;
}

// The UI half of one display stream.
class DisplayEndpoint {
 public:
  // Regular views take the app's frames through this stream's |front|
  // (gap 5); guest views pass none. The device copies a frame on its own
  // sequence; the frame's release holds its front, so the slot's mapping
  // stays alive even if this stream retires.
  DisplayEndpoint(uint64_t stream_id,
                  float frame_rate,
                  scoped_refptr<VideoStreamFront> front,
                  scoped_refptr<DisplayFeed> feed)
      : stream_id_(stream_id),
        frame_rate_(frame_rate),
        front_(std::move(front)),
        feed_(std::move(feed)) {}
  ~DisplayEndpoint() { feed_->End(); }

  uint64_t stream_id() const { return stream_id_; }
  VideoStreamFront* front() const { return front_.get(); }

  // Regular views: a frame the app submitted through this stream's front.
  void QueueFrontFrame(SubmittedVideoFrame frame) {
    auto release = base::BindOnce(
        [](scoped_refptr<VideoStreamFront> front, VideoFrameCredit credit) {
          front->ReleaseSlot(credit);
        },
        front_, frame.slot.credit);
    const auto bytes = front_->Read(frame.slot.credit);
    if (bytes.empty()) {
      std::move(release).Run();  // Retired: nothing more is delivered.
      return;
    }
    Deliver(frame.slot.format, bytes, frame.captured,
            alloy::capture::ToChromiumColorSpace(frame.slot.format.pixel_format,
                                                 frame.color_space),
            std::move(release));
  }

  // Guest views: |bytes| is a mapped app slot, readable until |release|.
  // A frame submitted while muted is dropped (Clarification 3).
  bool DeliverFrame(VideoFrameFormat format,
                    base::span<const uint8_t> bytes,
                    base::TimeTicks captured,
                    const gfx::ColorSpace& color_space,
                    base::OnceClosure release) {
    const auto layout = VideoFrameLayout::ForFormat(format);
    if (front_ || !layout || bytes.size() < layout->bytes ||
        !IsNextCapture(captured)) {
      std::move(release).Run();
      return false;
    }
    last_capture_ = captured;
    if (muted_) {
      ++muted_drops_;
      std::move(release).Run();
      return true;
    }
    Deliver(format, bytes.first(layout->bytes), captured, color_space,
            std::move(release));
    return true;
  }

  bool SetMuted(bool muted) {
    if (front_ ? !front_->SetMuted(muted) : muted_ == muted) {
      return false;
    }
    muted_ = muted;
    feed_->Post(base::BindOnce(
        [](bool muted, AlloyDisplayDevice& device) { device.Muted(muted); },
        muted));
    return true;
  }

 private:
  bool IsNextCapture(base::TimeTicks captured) const {
    return !captured.is_null() &&
           (last_capture_.is_null() || captured >= last_capture_);
  }

  // |release| runs on UI once the device has copied the bytes, or at once
  // when there is no launched device to copy them.
  void Deliver(VideoFrameFormat format,
               base::span<const uint8_t> bytes,
               base::TimeTicks captured,
               const gfx::ColorSpace& color_space,
               base::OnceClosure release) {
    const auto chromium =
        alloy::capture::ToChromiumCameraFormat({format, frame_rate_});
    CHECK(chromium);
    if (first_capture_.is_null()) {
      first_capture_ = captured;
    }
    feed_->Post(base::BindOnce(
        [](base::span<const uint8_t> bytes, media::VideoCaptureFormat format,
           gfx::ColorSpace color_space, base::TimeTicks captured,
           base::TimeDelta timestamp, base::ScopedClosureRunner done,
           AlloyDisplayDevice& device) {
          device.Frame(bytes, format, color_space, captured, timestamp);
        },
        bytes, *chromium, color_space, captured, captured - first_capture_,
        base::ScopedClosureRunner(base::BindPostTask(
            GetUIThreadTaskRunner({}), std::move(release)))));
  }

  const uint64_t stream_id_;
  const float frame_rate_;
  const scoped_refptr<VideoStreamFront> front_;
  const scoped_refptr<DisplayFeed> feed_;
  bool muted_ = false;
  uint64_t muted_drops_ = 0;
  base::TimeTicks first_capture_;
  base::TimeTicks last_capture_;
};

class BrowserDisplayTransport final : public DisplayTransport {
 public:
  using Refresh = base::RepeatingCallback<void(Endpoint)>;

  // |app_pools|: regular views take app frames through a front per stream;
  // guest views don't.
  BrowserDisplayTransport(Refresh refresh, bool app_pools)
      : refresh_(std::move(refresh)), app_pools_(app_pools) {}
  ~BrowserDisplayTransport() override {
    for (const auto& [endpoint, stream] : endpoints_) {
      Registry().Take(AlloyDisplayEndpointId(endpoint));
    }
  }

  scoped_refptr<VideoStreamFront> MakeFront(
      Endpoint endpoint,
      const DisplayStreamInfo& info) override {
    if (!app_pools_) {
      return nullptr;
    }
    return base::MakeRefCounted<VideoStreamFront>(
        base::SequencedTaskRunner::GetCurrentDefault(), info.owner,
        std::nullopt,
        base::BindRepeating(&BrowserDisplayTransport::OnFrontFrame,
                            weak_factory_.GetWeakPtr(), endpoint));
  }

  void Register(Endpoint endpoint,
                const DisplayStreamInfo& info,
                VideoStartSettings settings,
                scoped_refptr<VideoStreamFront> front,
                base::OnceCallback<void(bool)> ready) override {
    // Regular views need the stream's started front; guest views have none.
    const bool usable = app_pools_ ? front && front->configured() : !front;
    if (!usable || endpoints_.contains(endpoint)) {
      std::move(ready).Run(false);
      return;
    }
    auto feed = base::MakeRefCounted<DisplayFeed>(
        base::BindRepeating(refresh_, endpoint));
    Registry().Add(AlloyDisplayEndpointId(endpoint), feed);
    endpoints_.emplace(endpoint, std::make_unique<DisplayEndpoint>(
                                     info.owner.generation,
                                     settings.actual_format.frame_rate,
                                     std::move(front), std::move(feed)));
    std::move(ready).Run(true);
  }

  void Revoke(Endpoint endpoint) override {
    Registry().Take(AlloyDisplayEndpointId(endpoint));
    endpoints_.erase(endpoint);
  }

  DisplayEndpoint* FindStream(uint64_t stream_id) const {
    for (const auto& [endpoint, stream] : endpoints_) {
      if (stream->stream_id() == stream_id) {
        return stream.get();
      }
    }
    return nullptr;
  }

 private:
  // A frame the app submitted; a slot no endpoint of that front takes goes
  // back at once.
  void OnFrontFrame(Endpoint endpoint,
                    scoped_refptr<VideoStreamFront> front,
                    SubmittedVideoFrame frame) {
    const auto found = endpoints_.find(endpoint);
    if (found == endpoints_.end() || found->second->front() != front.get()) {
      front->ReleaseSlot(frame.slot.credit);
      return;
    }
    found->second->QueueFrontFrame(frame);
  }

  const Refresh refresh_;
  const bool app_pools_;
  std::map<Endpoint, std::unique_ptr<DisplayEndpoint>> endpoints_;
  base::WeakPtrFactory<BrowserDisplayTransport> weak_factory_{this};
};

class DisplayView final : public WebContentsObserver,
                          public WebContentsUserData<DisplayView> {
 public:
  ~DisplayView() override { Close(); }
  void WebContentsDestroyed() override { Close(); }

  DisplayBroker* broker() { return broker_.get(); }
  DisplayEndpoint* FindStream(uint64_t stream_id) const {
    return transport_ ? transport_->FindStream(stream_id) : nullptr;
  }

  // Requests end, streams end with |reason|, then the provider's OnUnbound;
  // the view can be bound again.
  void Unbind(CaptureEndReason reason) {
    if (broker_) {
      transport_ = nullptr;
      broker_->Unbind(reason);
      broker_.reset();
    }
  }

  bool Bind(std::shared_ptr<DisplayProvider> provider, bool app_pools) {
    if (!provider || broker_) {
      return false;
    }
    auto transport = std::make_unique<BrowserDisplayTransport>(
        base::BindRepeating(&DisplayView::OnRefresh,
                            weak_factory_.GetWeakPtr()),
        app_pools);
    transport_ = transport.get();
    // Display audio goes through the AudioService ingress the microphone
    // uses, in every view type; guest views feed it from the app's ring.
    broker_ = std::make_unique<DisplayBroker>(
        std::move(provider), std::move(transport),
        GetOrCreateAlloyCaptureViewOwner(*web_contents()),
        alloy::capture::CreateBrowserMicrophoneTransport());
    return true;
  }

 private:
  friend class WebContentsUserData<DisplayView>;
  explicit DisplayView(WebContents* view)
      : WebContentsObserver(view), WebContentsUserData(*view) {}

  void OnRefresh(DisplayBroker::Endpoint endpoint) {
    if (broker_) {
      broker_->RequestRefresh(endpoint);
    }
  }

  void Close() { Unbind(CaptureEndReason::kViewClosed); }

  std::unique_ptr<DisplayBroker> broker_;
  raw_ptr<BrowserDisplayTransport> transport_ = nullptr;
  base::WeakPtrFactory<DisplayView> weak_factory_{this};
  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

WEB_CONTENTS_USER_DATA_KEY_IMPL(DisplayView);

DisplayView* FindDisplayView(WebContents& view) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  return view.IsBeingDestroyed() ? nullptr : DisplayView::FromWebContents(&view);
}

}  // namespace

bool IsAlloyDisplayEndpoint(std::string_view id) {
  return id.starts_with(kAlloyDisplayEndpointPrefix);
}

std::string AlloyDisplayEndpointId(base::UnguessableToken endpoint) {
  return kAlloyDisplayEndpointPrefix + endpoint.ToString();
}

blink::mojom::MediaStreamRequestResult AlloyStartFailureResult(
    CaptureStartFailure failure) {
  using Result = blink::mojom::MediaStreamRequestResult;
  switch (failure) {
    case CaptureStartFailure::kBusy:
      return Result::DEVICE_IN_USE;
    case CaptureStartFailure::kNotFound:
      return Result::NO_HARDWARE;
    case CaptureStartFailure::kNotAllowed:
      return Result::PERMISSION_DENIED;
    case CaptureStartFailure::kError:
      return Result::FAILED_DUE_TO_SHUTDOWN_OTHER;
  }
  return Result::FAILED_DUE_TO_SHUTDOWN_OTHER;
}

media::mojom::DisplayMediaInformationPtr AlloyDisplayMediaInformation(
    const alloy::capture::DisplaySource& source) {
  using Surface = media::mojom::DisplayCaptureSurfaceType;
  Surface surface = Surface::MONITOR;
  switch (source.surface) {
    case DisplaySurface::kMonitor:
      surface = Surface::MONITOR;
      break;
    case DisplaySurface::kWindow:
      surface = Surface::WINDOW;
      break;
    case DisplaySurface::kBrowser:
      surface = Surface::BROWSER;
      break;
  }
  // The app's source is a logical surface without a Chromium capture handle.
  return media::mojom::DisplayMediaInformation::New(
      surface, /*logical_surface=*/true, media::mojom::CursorCaptureType::NEVER,
      /*capture_handle=*/nullptr, /*initial_zoom_level=*/100);
}

bool BindAlloyDisplay(WebContents& view,
                      std::shared_ptr<DisplayProvider> provider) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  return !view.IsBeingDestroyed() &&
         DisplayView::GetOrCreateForWebContents(&view)->Bind(
             std::move(provider), /*app_pools=*/true);
}

void UnbindAlloyDisplay(WebContents& view) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (auto* state = DisplayView::FromWebContents(&view)) {
    state->Unbind(CaptureEndReason::kUnbound);
  }
}

void RevokeAlloyDisplayCapture(WebContents& view,
                               uint64_t document,
                               uint32_t kinds) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = DisplayView::FromWebContents(&view);
  if (state && state->broker()) {
    state->broker()->RevokeDocument(document, kinds);
  }
}

bool HasAlloyDisplayVideoStreamForDocument(WebContents& view,
                                           uint64_t document) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = DisplayView::FromWebContents(&view);
  return state && state->broker() &&
         state->broker()->HasActiveVideoStream(document);
}

bool BindAlloyGuestDisplay(WebContents& view,
                           std::shared_ptr<DisplayProvider> provider) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  return !view.IsBeingDestroyed() &&
         DisplayView::GetOrCreateForWebContents(&view)->Bind(
             std::move(provider), /*app_pools=*/false);
}

bool DeliverAlloyDisplayFrame(WebContents& view,
                              uint64_t stream_id,
                              VideoFrameFormat format,
                              base::span<const uint8_t> bytes,
                              base::TimeTicks captured,
                              const gfx::ColorSpace& color_space,
                              base::OnceClosure release) {
  auto* state = FindDisplayView(view);
  auto* stream = state ? state->FindStream(stream_id) : nullptr;
  if (!stream) {
    std::move(release).Run();
    return false;
  }
  return stream->DeliverFrame(format, bytes, captured, color_space,
                              std::move(release));
}

bool WriteAlloyDisplayFrame(WebContents& view,
                            uint64_t stream_id,
                            VideoFrameFormat format,
                            base::span<const AlloyCameraPlane> planes,
                            base::TimeTicks captured,
                            alloy::capture::VideoColorSpace color_space) {
  auto* state = FindDisplayView(view);
  auto* stream = state ? state->FindStream(stream_id) : nullptr;
  auto* front = stream ? stream->front() : nullptr;
  return front && alloy::capture::WriteVideoFrame(*front, format, planes,
                                                  captured, color_space);
}

bool PushAlloyDisplayAudio(WebContents& view,
                           uint64_t stream_id,
                           alloy::capture::MicrophonePacket packet) {
  auto* state = FindDisplayView(view);
  return state && state->broker() &&
         state->broker()->PushAudio(stream_id, std::move(packet));
}

alloy::capture::AudioWriteResult WriteAlloyDisplayAudio(
    WebContents& view,
    uint64_t stream_id,
    const float* interleaved,
    size_t frames,
    base::TimeTicks first_sample,
    uint32_t frames_lost_before) {
  auto* state = FindDisplayView(view);
  return state && state->broker()
             ? state->broker()->WriteAudio(stream_id, interleaved, frames,
                                           first_sample, frames_lost_before)
             : alloy::capture::AudioWriteResult::kEnded;
}

bool SetAlloyDisplayMuted(WebContents& view, uint64_t stream_id, bool muted) {
  auto* state = FindDisplayView(view);
  auto* stream = state ? state->FindStream(stream_id) : nullptr;
  if (stream) {
    return stream->SetMuted(muted);
  }
  // A display audio stream (clarification 3).
  return state && state->broker() &&
         state->broker()->SetAudioMuted(stream_id, muted);
}

bool EndAlloyDisplayStream(WebContents& view, uint64_t stream_id) {
  auto* state = FindDisplayView(view);
  return state && state->broker() && state->broker()->EndStream(stream_id);
}

bool FailAlloyDisplayStream(WebContents& view, uint64_t stream_id) {
  auto* state = FindDisplayView(view);
  return state && state->broker() && state->broker()->DeviceError(stream_id);
}

bool AlloyDisplayProtocolFault(WebContents& view, uint64_t stream_id) {
  auto* state = FindDisplayView(view);
  return state && state->broker() && state->broker()->ProtocolFault(stream_id);
}

std::unique_ptr<media::VideoCaptureDevice> TakeAlloyDisplayDevice(
    const std::string& device_id) {
  DCHECK_CURRENTLY_ON(BrowserThread::IO);
  if (!IsAlloyDisplayEndpoint(device_id)) {
    return nullptr;
  }
  auto feed = Registry().Take(device_id);
  return feed ? std::make_unique<AlloyDisplayDevice>(std::move(feed)) : nullptr;
}

AlloyDisplayAdmission::AlloyDisplayAdmission(RenderFrameHost& frame)
    : document_(frame.GetWeakDocumentPtr()),
      owner_(AlloyDocumentStateOwner(&frame)),
      document_id_(GetOrCreateAlloyCaptureDocumentID(frame)) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
}

AlloyDisplayAdmission::~AlloyDisplayAdmission() = default;

RenderFrameHost* AlloyDisplayAdmission::GetLiveFrame() const {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* frame = document_.AsRenderFrameHostIfValid();
  return owner_ && frame && frame->IsActive() && frame->IsRenderFrameLive() &&
                 AlloyDocumentStateOwner(frame).get() == owner_.get() &&
                 document_id_ && GetAlloyCaptureDocumentID(*frame) == document_id_
             ? frame
             : nullptr;
}

alloy::capture::CaptureRelease AlloyDisplayAdmission::ReleaseFor(
    DisplayBroker::Endpoint endpoint) const {
  auto* frame = GetLiveFrame();
  auto* view = frame ? WebContents::FromRenderFrameHost(frame) : nullptr;
  auto* state = view ? FindDisplayView(*view) : nullptr;
  return state && state->broker() ? state->broker()->ReleaseFor(endpoint)
                                  : alloy::capture::CaptureRelease();
}

alloy::capture::CaptureRelease AlloyDisplayAdmission::Request(
    const MediaStreamRequest& request,
    DisplayBroker::RequestReady ready) const {
  auto* frame = GetLiveFrame();
  auto* view = frame ? WebContents::FromRenderFrameHost(frame) : nullptr;
  auto* state = view ? FindDisplayView(*view) : nullptr;
  if (!state || !state->broker()) {
    // No display provider bound: deny, with no native or CEF fallback.
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotAllowed));
    return {};
  }
  DisplayBroker::RequestReady checked = base::BindOnce(
      [](WeakDocumentPtr document, DisplayBroker::RequestReady ready,
         base::expected<DisplayBroker::Granted, CaptureStartFailure> result) {
        if (!document.AsRenderFrameHostIfValid()) {
          result = base::unexpected(CaptureStartFailure::kNotAllowed);
        }
        std::move(ready).Run(std::move(result));
      },
      document_, std::move(ready));
  DisplayRequestInfo info;
  info.origin = request.url_origin.Serialize();
  info.embedding_origin =
      frame->GetMainFrame()->GetLastCommittedOrigin().Serialize();
  info.main_frame = !frame->GetParent();
  info.user_gesture = request.user_gesture;
  info.audio_requested =
      request.audio_type == blink::mojom::MediaStreamType::DISPLAY_AUDIO_CAPTURE;
  switch (request.preferred_display_surface) {
    case blink::mojom::PreferredDisplaySurface::MONITOR:
      info.preferred_surface = DisplaySurface::kMonitor;
      break;
    case blink::mojom::PreferredDisplaySurface::WINDOW:
      info.preferred_surface = DisplaySurface::kWindow;
      break;
    case blink::mojom::PreferredDisplaySurface::BROWSER:
      info.preferred_surface = DisplaySurface::kBrowser;
      break;
    case blink::mojom::PreferredDisplaySurface::NO_PREFERENCE:
      break;
  }
  return state->broker()->Request(document_id_, std::move(info),
                                 std::move(checked));
}

}  // namespace content
