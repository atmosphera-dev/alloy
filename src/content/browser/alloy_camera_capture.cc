// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/alloy_camera_capture.h"

#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <utility>
#include <variant>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/task/sequenced_task_runner.h"
#include "base/memory/unsafe_shared_memory_region.h"
#include "base/supports_user_data.h"
#include "brave/alloy/guest/capture/camera_broker.h"
#include "content/browser/alloy_display_capture.h"
#include "content/browser/alloy_microphone_capture.h"
#include "content/browser/media/media_devices_util.h"
#include "content/public/browser/alloy_document_state.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/media_stream_request.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/video_capture_service.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "media/capture/mojom/video_capture_buffer.mojom.h"
#include "media/capture/video/alloy_camera_endpoint.h"
#include "media/capture/video/video_capture_device_info.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "services/network/public/mojom/permissions_policy/permissions_policy_feature.mojom.h"
#include "services/video_capture/public/mojom/constants.mojom.h"
#include "services/video_capture/public/mojom/producer.mojom.h"
#include "services/video_capture/public/mojom/video_capture_service.mojom.h"
#include "services/video_capture/public/mojom/video_source_provider.mojom.h"
#include "services/video_capture/public/mojom/virtual_device.mojom.h"
#include "third_party/blink/public/mojom/mediastream/media_devices.mojom.h"
#include "ui/gfx/color_space.h"
#include "url/origin.h"

namespace content {
namespace {
using alloy::capture::CameraBroker;
using alloy::capture::CameraCatalogEntry;
using alloy::capture::CaptureEndReason;
using alloy::capture::CameraProvider;
using alloy::capture::CaptureStartFailure;
using alloy::capture::VideoStartSettings;
using alloy::capture::CameraStreamInfo;
using alloy::capture::CameraTransport;
using alloy::capture::VideoFrameCredit;
using alloy::capture::VideoFrameFormat;
using alloy::capture::VideoFrameLayout;
using alloy::capture::SubmittedVideoFrame;
using alloy::capture::VideoStreamFront;

// One browser-private ingress pipe per admitted stream. QueryVersion on the
// device pipe can only return once the service has bound the receiver; a
// round trip on the source-provider pipe would not prove device registration.
class CameraEndpoint final : public video_capture::mojom::Producer {
 public:
  // Regular views take the app's frames through this stream's |front|
  // (gap 5). Guest views pass no front: the app's sealed slots arrive
  // already mapped.
  CameraEndpoint(uint64_t stream_id,
                 float frame_rate,
                 std::vector<VideoFrameFormat> formats,
                 scoped_refptr<VideoStreamFront> front)
      : stream_id_(stream_id),
        frame_rate_(frame_rate),
        formats_(std::move(formats)),
        front_(std::move(front)) {}
  ~CameraEndpoint() override = default;

  uint64_t stream_id() const { return stream_id_; }
  VideoStreamFront* front() const { return front_.get(); }

  // Regular views: a frame the app submitted through a front. The slot goes
  // back to that front once read; a frame of an earlier stream of this
  // device (RECONFIGURE) is dropped.
  void QueueFrontFrame(scoped_refptr<VideoStreamFront> front,
                       SubmittedVideoFrame frame) {
    const auto bytes = front->Read(frame.slot.credit);
    base::ScopedClosureRunner release(base::BindOnce(
        [](scoped_refptr<VideoStreamFront> front, VideoFrameCredit credit) {
          front->ReleaseSlot(credit);
        },
        front, frame.slot.credit));
    if (front != front_ || bytes.empty()) {
      return;
    }
    Queue(Frame{frame.slot.format, bytes, frame.captured,
                alloy::capture::ToChromiumColorSpace(
                    frame.slot.format.pixel_format, frame.color_space),
                std::move(release)});
  }

  // Guest views: |bytes| stays readable until |release| runs.
  bool DeliverFrame(VideoFrameFormat format,
                    base::span<const uint8_t> bytes,
                    base::TimeTicks captured,
                    const gfx::ColorSpace& color_space,
                    base::OnceClosure release) {
    base::ScopedClosureRunner done(std::move(release));
    const auto layout = VideoFrameLayout::ForFormat(format);
    if (front_ || !layout || bytes.size() < layout->bytes ||
        !std::ranges::contains(formats_, format) || !IsNextCapture(captured)) {
      return false;
    }
    last_capture_ = captured;
    Queue(Frame{format, bytes.first(layout->bytes), captured, color_space,
                std::move(done)});
    return true;
  }

  // RECONFIGURE: the same Chromium device carries the app's new stream. The
  // old stream's queued frames are dropped; its stream ID no longer
  // addresses this endpoint.
  void Reconfigure(uint64_t stream_id,
                   float frame_rate,
                   std::vector<VideoFrameFormat> formats,
                   scoped_refptr<VideoStreamFront> front) {
    std::erase_if(pending_, [](const auto& item) {
      return std::holds_alternative<Frame>(item);
    });
    stream_id_ = stream_id;
    frame_rate_ = frame_rate;
    formats_ = std::move(formats);
    // A frame still waiting for its buffer holds its own front until
    // OnFrameBuffer releases the slot.
    front_ = std::move(front);
    if (front_ && muted_) {
      front_->SetMuted(true);
    }
  }

  bool SetMuted(bool muted) {
    if (front_ ? !front_->SetMuted(muted) : muted_ == muted) {
      return false;
    }
    muted_ = muted;
    pending_.emplace_back(muted);
    Drain();
    return true;
  }

  void Register(const std::string& id,
                const media::VideoCaptureFormat& format,
                base::OnceCallback<void(bool)> ready,
                base::OnceClosure disconnected) {
    ready_ = std::move(ready);
    disconnected_ = std::move(disconnected);
    GetVideoCaptureService().ConnectToVideoSourceProvider(
        source_provider_.BindNewPipeAndPassReceiver());
    source_provider_.set_disconnect_handler(DisconnectHandler());
    mojo::PendingRemote<video_capture::mojom::Producer> producer;
    producer_.Bind(producer.InitWithNewPipeAndPassReceiver());
    producer_.set_disconnect_handler(DisconnectHandler());
    // The private endpoint is unnamed. The page sees the catalog label, not
    // the virtual service's descriptor.
    media::VideoCaptureDeviceInfo info(media::VideoCaptureDeviceDescriptor(
        std::string(), id, media::VideoCaptureApi::VIRTUAL_DEVICE));
    info.supported_formats.push_back(format);
    source_provider_->AddSharedMemoryVirtualDevice(
        info, std::move(producer), device_.BindNewPipeAndPassReceiver(),
        base::BindOnce(&CameraEndpoint::OnRegistered,
                       weak_factory_.GetWeakPtr()));
    device_.set_disconnect_handler(DisconnectHandler());
  }

  void OnNewBuffer(int32_t id,
                   media::mojom::VideoBufferHandlePtr handle,
                   OnNewBufferCallback callback) override {
    if (handle->is_unsafe_shmem_region()) {
      auto mapping = handle->get_unsafe_shmem_region().Map();
      if (mapping.IsValid()) {
        mappings_.insert_or_assign(id, std::move(mapping));
      }
    }
    std::move(callback).Run();
  }

  void OnBufferRetired(int32_t id) override { mappings_.erase(id); }

 private:
  struct Frame {
    VideoFrameFormat format;
    base::span<const uint8_t> bytes;
    base::TimeTicks captured;
    gfx::ColorSpace color_space;
    // Returns the slot (regular front or guest app slot) once read.
    base::ScopedClosureRunner release;
  };

  bool IsNextCapture(base::TimeTicks captured) const {
    return !captured.is_null() &&
           (last_capture_.is_null() || captured >= last_capture_);
  }

  void Queue(Frame frame) {
    if (first_capture_.is_null()) {
      first_capture_ = frame.captured;
    }
    pending_.emplace_back(std::move(frame));
    Drain();
  }

  void Drain() {
    // Keep the slot, not a borrowed view of it, across the asynchronous
    // reservation. The pool limits queued frames to the advertised capacity.
    while (!waiting_for_buffer_ && !pending_.empty()) {
      auto item = std::move(pending_.front());
      pending_.pop_front();
      if (const auto* muted = std::get_if<bool>(&item)) {
        device_->SetAlloyCameraMuted(*muted);
        continue;
      }
      auto frame = std::get<Frame>(std::move(item));
      const auto format = alloy::capture::ToChromiumCameraFormat(
          {frame.format, frame_rate_});
      CHECK(format);
      waiting_for_buffer_ = true;
      device_->RequestFrameBuffer(
          format->frame_size, format->pixel_format, nullptr,
          base::BindOnce(&CameraEndpoint::OnFrameBuffer,
                         weak_factory_.GetWeakPtr(), std::move(frame), *format));
    }
  }

  void OnFrameBuffer(Frame frame, media::VideoCaptureFormat format, int32_t id) {
    const auto src = frame.bytes;
    if (id != video_capture::mojom::kInvalidBufferId) {
      const auto mapping = mappings_.find(id);
      if (mapping == mappings_.end() || src.empty() ||
          mapping->second.size() < src.size()) {
        // A returned ID must already have a valid mapping. Resetting the
        // endpoint releases the service's outstanding buffer reservation.
        // Release the slot before OnDisconnected() can synchronously revoke
        // and destroy this endpoint.
        frame.release.RunAndReset();
        OnDisconnected();
        return;
      }
      mapping->second.GetMemoryAsSpan<uint8_t>(src.size()).copy_from(src);
      auto info = media::mojom::VideoFrameInfo::New();
      info->timestamp = frame.captured - first_capture_;
      info->pixel_format = format.pixel_format;
      info->coded_size = format.frame_size;
      info->visible_rect = gfx::Rect(format.frame_size);
      info->natural_size = format.frame_size;
      info->metadata.frame_rate = format.frame_rate;
      info->metadata.reference_time = frame.captured;
      info->color_space = frame.color_space;
      device_->OnFrameReadyInBuffer(id, std::move(info));
    }
    frame.release.RunAndReset();
    waiting_for_buffer_ = false;
    Drain();
  }

  base::OnceClosure DisconnectHandler() {
    return base::BindOnce(&CameraEndpoint::OnDisconnected,
                          weak_factory_.GetWeakPtr());
  }

  void OnRegistered(
      video_capture::mojom::VideoSourceProvider::AddVirtualDeviceResult result) {
    if (result != video_capture::mojom::VideoSourceProvider::
                      AddVirtualDeviceResult::kSuccess) {
      OnDisconnected();
      return;
    }
    if (ready_) {
      std::move(ready_).Run(true);
    }
  }

  void OnDisconnected() {
    weak_factory_.InvalidateWeakPtrs();
    if (ready_) {
      std::move(ready_).Run(false);
    } else if (disconnected_) {
      std::move(disconnected_).Run();
    }
  }

  uint64_t stream_id_;
  float frame_rate_;
  std::vector<VideoFrameFormat> formats_;
  scoped_refptr<VideoStreamFront> front_;
  bool muted_ = false;
  std::deque<std::variant<Frame, bool>> pending_;
  base::TimeTicks first_capture_;
  base::TimeTicks last_capture_;
  bool waiting_for_buffer_ = false;
  base::OnceCallback<void(bool)> ready_;
  base::OnceClosure disconnected_;
  mojo::Remote<video_capture::mojom::VideoSourceProvider> source_provider_;
  mojo::Receiver<video_capture::mojom::Producer> producer_{this};
  mojo::Remote<video_capture::mojom::SharedMemoryVirtualDevice> device_;
  std::map<int32_t, base::WritableSharedMemoryMapping> mappings_;
  base::WeakPtrFactory<CameraEndpoint> weak_factory_{this};
};

class BrowserCameraTransport final : public CameraTransport {
 public:
  using Disconnect = base::RepeatingCallback<void(Endpoint)>;

  // |app_pools|: regular views take app frames through a front per stream;
  // guest views don't.
  BrowserCameraTransport(Disconnect disconnected, bool app_pools)
      : disconnected_(std::move(disconnected)), app_pools_(app_pools) {}
  ~BrowserCameraTransport() override = default;

  scoped_refptr<VideoStreamFront> MakeFront(
      Endpoint endpoint,
      const CameraStreamInfo& info) override {
    if (!app_pools_) {
      return nullptr;
    }
    return base::MakeRefCounted<VideoStreamFront>(
        base::SequencedTaskRunner::GetCurrentDefault(), info.owner,
        FrameFormats(info),
        base::BindRepeating(&BrowserCameraTransport::OnFrontFrame,
                            weak_factory_.GetWeakPtr(), endpoint));
  }

  void Register(Endpoint endpoint,
                const CameraStreamInfo& info,
                VideoStartSettings settings,
                scoped_refptr<VideoStreamFront> front,
                base::OnceCallback<void(bool)> ready) override {
    const auto format =
        alloy::capture::ToChromiumCameraFormat(settings.actual_format);
    if (!format || endpoints_.contains(endpoint) || !IsUsable(front.get())) {
      std::move(ready).Run(false);
      return;
    }
    auto device = std::make_unique<CameraEndpoint>(
        info.owner.generation, settings.actual_format.frame_rate,
        FrameFormats(info), std::move(front));
    auto* ingress = device.get();
    endpoints_.emplace(endpoint, std::move(device));
    ingress->Register(media::AlloyCameraEndpointId(endpoint), *format,
                      std::move(ready),
                      base::BindOnce(disconnected_, endpoint));
  }

  void Reconfigure(Endpoint endpoint,
                   const CameraStreamInfo& info,
                   VideoStartSettings settings,
                   scoped_refptr<VideoStreamFront> front,
                   base::OnceCallback<void(bool)> ready) override {
    const auto found = endpoints_.find(endpoint);
    if (found == endpoints_.end() ||
        !alloy::capture::ToChromiumCameraFormat(settings.actual_format) ||
        !IsUsable(front.get())) {
      std::move(ready).Run(false);
      return;
    }
    found->second->Reconfigure(info.owner.generation,
                               settings.actual_format.frame_rate,
                               FrameFormats(info), std::move(front));
    std::move(ready).Run(true);
  }

  void Revoke(Endpoint endpoint) override { endpoints_.erase(endpoint); }

  // The endpoint behind Chromium's device ID, if this view issued it.
  std::optional<Endpoint> FindDevice(const std::string& device_id) const {
    for (const auto& [endpoint, ingress] : endpoints_) {
      if (media::AlloyCameraEndpointId(endpoint) == device_id) {
        return endpoint;
      }
    }
    return std::nullopt;
  }

  CameraEndpoint* FindStream(uint64_t stream_id) const {
    for (const auto& [endpoint, ingress] : endpoints_) {
      if (ingress->stream_id() == stream_id) {
        return ingress.get();
      }
    }
    return nullptr;
  }

 private:
  static std::vector<VideoFrameFormat> FrameFormats(
      const CameraStreamInfo& info) {
    std::vector<VideoFrameFormat> frames;
    for (const auto& advertised : info.formats) {
      frames.push_back(advertised.frame);
    }
    return frames;
  }

  // Regular views need the stream's started front; guest views have none.
  bool IsUsable(const VideoStreamFront* front) const {
    return app_pools_ ? front && front->configured() : !front;
  }

  // A frame the app submitted; a slot no endpoint takes goes back at once.
  void OnFrontFrame(Endpoint endpoint,
                    scoped_refptr<VideoStreamFront> front,
                    SubmittedVideoFrame frame) {
    const auto found = endpoints_.find(endpoint);
    if (found == endpoints_.end()) {
      front->ReleaseSlot(frame.slot.credit);
      return;
    }
    found->second->QueueFrontFrame(std::move(front), frame);
  }

  const Disconnect disconnected_;
  const bool app_pools_;
  std::map<Endpoint, std::unique_ptr<CameraEndpoint>> endpoints_;
  base::WeakPtrFactory<BrowserCameraTransport> weak_factory_{this};
};

class CameraView final : public WebContentsObserver,
                         public WebContentsUserData<CameraView> {
 public:
  ~CameraView() override { Close(); }
  void WebContentsDestroyed() override { Close(); }

  const std::vector<CameraCatalogEntry>& catalog() const { return catalog_; }
  CameraBroker* broker() { return broker_.get(); }
  CameraEndpoint* FindStream(uint64_t stream_id) const {
    return transport_ ? transport_->FindStream(stream_id) : nullptr;
  }

  // Chromium (re)starts the page's device in |requested|.
  void OnDeviceStarting(const std::string& device_id,
                        const media::VideoCaptureFormat& requested) {
    const auto endpoint = transport_ ? transport_->FindDevice(device_id)
                                     : std::nullopt;
    if (endpoint) {
      broker_->Reconfigure(*endpoint, requested);
    }
  }

  bool SetCatalog(std::vector<CameraCatalogEntry> catalog) {
    if (!broker_ || !alloy::capture::IsValidCameraCatalog(catalog)) {
      return false;
    }
    const auto before = catalog_;
    const auto removed = alloy::capture::RemovedCameraIds(catalog_, catalog);
    catalog_ = std::move(catalog);
    auto* requests = GetOrCreateAlloyDeviceRequests(*web_contents());
    for (const auto& device : removed) {
      requests->RemoveCamera(device);
    }
    broker_->CatalogReplaced(removed);
    if (alloy::capture::HasVisibleCameraCatalogChanged(before, catalog_)) {
      NotifyCatalogChanged();
    }
    return true;
  }

  // Requests end, streams end with |reason|, grants drop, then the
  // provider's OnUnbound; the view can be bound again.
  void Unbind(CaptureEndReason reason) {
    const bool had_devices = !catalog_.empty();
    if (broker_) {
      transport_ = nullptr;
      broker_->Unbind(reason);
      broker_.reset();
    }
    catalog_.clear();
    if (had_devices) {
      NotifyCatalogChanged();
    }
  }

  bool Bind(std::shared_ptr<CameraProvider> provider,
            std::vector<CameraCatalogEntry> catalog,
            bool app_pools) {
    if (!provider || broker_ || !alloy::capture::IsValidCameraCatalog(catalog)) {
      return false;
    }
    auto owner = GetOrCreateAlloyCaptureViewOwner(*web_contents());
    if (!owner) {
      return false;
    }
    view_id_ = owner->view_id();
    auto transport = std::make_unique<BrowserCameraTransport>(
        base::BindRepeating(&CameraView::OnDisconnected, base::Unretained(this)),
        app_pools);
    transport_ = transport.get();
    broker_ = std::make_unique<CameraBroker>(
        std::move(provider), std::move(transport), std::move(owner));
    GetOrCreateAlloyDeviceRequests(*web_contents())
        ->SetCamera(broker_->GetWeakPtr());
    catalog_ = std::move(catalog);
    // The binding's first catalog is accepted too (decision (f)).
    broker_->CatalogReplaced({});
    if (!catalog_.empty()) {
      NotifyCatalogChanged();
    }
    return true;
  }

 private:
  friend class WebContentsUserData<CameraView>;
  explicit CameraView(WebContents* view)
      : WebContentsObserver(view), WebContentsUserData(*view) {}

  void NotifyCatalogChanged() const {
    if (!view_id_) {
      return;
    }
    blink::WebMediaDeviceInfoArray devices;
    devices.reserve(catalog_.size());
    for (const auto& entry : catalog_) {
      devices.emplace_back(entry.id, entry.label, entry.group_id);
    }
    NotifyAlloyMediaDevicesChanged(
        view_id_, blink::mojom::MediaDeviceType::kMediaVideoInput,
        std::move(devices));
  }

  void OnDisconnected(CameraBroker::Endpoint endpoint) {
    broker_->Retire(endpoint, CaptureEndReason::kDisconnected);
  }

  void Close() { Unbind(CaptureEndReason::kViewClosed); }

  uint64_t view_id_ = 0;
  std::unique_ptr<CameraBroker> broker_;
  raw_ptr<BrowserCameraTransport> transport_ = nullptr;
  std::vector<CameraCatalogEntry> catalog_;
  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

WEB_CONTENTS_USER_DATA_KEY_IMPL(CameraView);
}  // namespace

bool BindAlloyCamera(WebContents& view,
                     std::shared_ptr<CameraProvider> provider,
                     std::vector<CameraCatalogEntry> catalog) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  return !view.IsBeingDestroyed() &&
         CameraView::GetOrCreateForWebContents(&view)->Bind(
             std::move(provider), std::move(catalog), /*app_pools=*/true);
}

void UnbindAlloyCamera(WebContents& view) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (auto* state = CameraView::FromWebContents(&view)) {
    state->Unbind(CaptureEndReason::kUnbound);
  }
}

void RevokeAlloyCameraGrants(WebContents& view, uint64_t document) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = CameraView::FromWebContents(&view);
  if (state && state->broker()) {
    state->broker()->RevokeGrants(document);
  }
}

bool HasAlloyCameraGrantForDocument(WebContents& view, uint64_t document) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = CameraView::FromWebContents(&view);
  return state && state->broker() && state->broker()->HasAnyGrant(document);
}

std::vector<blink::mojom::VideoInputDeviceCapabilitiesPtr>
BuildAlloyVideoInputCapabilities(
    const std::vector<CameraCatalogEntry>& catalog,
    const MediaDeviceSaltAndOrigin& salt_and_origin) {
  std::vector<blink::mojom::VideoInputDeviceCapabilitiesPtr> devices;
  devices.reserve(catalog.size());
  for (const auto& entry : catalog) {
    auto capabilities = blink::mojom::VideoInputDeviceCapabilities::New();
    capabilities->device_id =
        GetHMACForRawMediaDeviceID(salt_and_origin, entry.id);
    capabilities->group_id = entry.group_id.empty()
        ? std::string()
        : GetHMACForRawMediaDeviceID(salt_and_origin, entry.group_id,
                                     /*use_group_salt=*/true);
    capabilities->require_native_format = true;
    for (const auto& format : entry.formats) {
      capabilities->formats.push_back(
          *alloy::capture::ToChromiumCameraFormat(format));
    }
    devices.push_back(std::move(capabilities));
  }
  return devices;
}

bool BindAlloyGuestCamera(WebContents& view,
                          std::shared_ptr<CameraProvider> provider,
                          std::vector<CameraCatalogEntry> catalog) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  return !view.IsBeingDestroyed() &&
         CameraView::GetOrCreateForWebContents(&view)->Bind(
             std::move(provider), std::move(catalog), /*app_pools=*/false);
}

bool DeliverAlloyCameraFrame(WebContents& view,
                             uint64_t stream_id,
                             VideoFrameFormat format,
                             base::span<const uint8_t> bytes,
                             base::TimeTicks captured,
                             const gfx::ColorSpace& color_space,
                             base::OnceClosure release) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = CameraView::FromWebContents(&view);
  auto* stream = state ? state->FindStream(stream_id) : nullptr;
  if (!stream) {
    std::move(release).Run();
    return false;
  }
  return stream->DeliverFrame(format, bytes, captured, color_space,
                              std::move(release));
}

bool WriteAlloyCameraFrame(WebContents& view,
                           uint64_t stream_id,
                           VideoFrameFormat format,
                           base::span<const AlloyCameraPlane> planes,
                           base::TimeTicks captured,
                           alloy::capture::VideoColorSpace color_space) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = CameraView::FromWebContents(&view);
  auto* stream = state ? state->FindStream(stream_id) : nullptr;
  auto* front = stream ? stream->front() : nullptr;
  return front && alloy::capture::WriteVideoFrame(*front, format, planes,
                                                  captured, color_space);
}

void OnAlloyCameraDeviceStarting(GlobalRenderFrameHostId frame,
                                 const std::string& device_id,
                                 const media::VideoCaptureFormat& requested) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* host = RenderFrameHost::FromID(frame);
  auto* view = host ? WebContents::FromRenderFrameHost(host) : nullptr;
  auto* state = view && !view->IsBeingDestroyed()
                    ? CameraView::FromWebContents(view)
                    : nullptr;
  if (state) {
    state->OnDeviceStarting(device_id, requested);
  }
}

bool SetAlloyCameraCatalog(WebContents& view,
                           std::vector<CameraCatalogEntry> catalog) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = view.IsBeingDestroyed() ? nullptr
                                        : CameraView::FromWebContents(&view);
  return state && state->SetCatalog(std::move(catalog));
}

bool EndAlloyCameraStream(WebContents& view, uint64_t stream_id) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = CameraView::FromWebContents(&view);
  auto* broker = state ? state->broker() : nullptr;
  return broker && broker->EndStream(stream_id);
}

bool FailAlloyCameraStream(WebContents& view, uint64_t stream_id) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = CameraView::FromWebContents(&view);
  auto* broker = state ? state->broker() : nullptr;
  return broker && broker->DeviceError(stream_id);
}

bool SetAlloyCameraMuted(WebContents& view, uint64_t stream_id, bool muted) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* state = CameraView::FromWebContents(&view);
  auto* stream = state ? state->FindStream(stream_id) : nullptr;
  return stream && stream->SetMuted(muted);
}

namespace {
uint64_t CaptureViewIdForFrame(RenderFrameHost& frame) {
  auto* view = WebContents::FromRenderFrameHost(&frame);
  auto owner = view && !view->IsBeingDestroyed()
                   ? GetOrCreateAlloyCaptureViewOwner(*view)
                   : nullptr;
  return owner ? owner->view_id() : 0;
}
}  // namespace

AlloyCameraAdmission::AlloyCameraAdmission(RenderFrameHost& frame)
    : document_(frame.GetWeakDocumentPtr()),
      owner_(AlloyDocumentStateOwner(&frame)),
      document_id_(GetOrCreateAlloyCaptureDocumentID(frame)),
      view_id_(CaptureViewIdForFrame(frame)) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
}

AlloyCameraAdmission::~AlloyCameraAdmission() = default;

RenderFrameHost* AlloyCameraAdmission::GetLiveFrame() const {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* frame = document_.AsRenderFrameHostIfValid();
  return owner_ && frame && frame->IsActive() && frame->IsRenderFrameLive() &&
                 AlloyDocumentStateOwner(frame).get() == owner_.get() &&
                 document_id_ && GetAlloyCaptureDocumentID(*frame) == document_id_
             ? frame
             : nullptr;
}

std::vector<CameraCatalogEntry> AlloyCameraAdmission::Catalog() const {
  auto* frame = GetLiveFrame();
  if (!frame) {
    return {};
  }
  auto* view = WebContents::FromRenderFrameHost(frame);
  auto* state = view && !view->IsBeingDestroyed()
                    ? CameraView::FromWebContents(view)
                    : nullptr;
  return state ? state->catalog() : std::vector<CameraCatalogEntry>();
}

blink::WebMediaDeviceInfoArray AlloyCameraAdmission::Enumerate() const {
  blink::WebMediaDeviceInfoArray devices;
  for (const auto& entry : Catalog()) {
    devices.emplace_back(entry.id, entry.label, entry.group_id);
  }
  return devices;
}

bool AlloyCameraAdmission::HasAnyGrant() const {
  auto* frame = GetLiveFrame();
  if (!frame ||
      !frame->IsFeatureEnabled(
          network::mojom::PermissionsPolicyFeature::kCamera)) {
    return false;
  }
  auto* view = WebContents::FromRenderFrameHost(frame);
  return view && !view->IsBeingDestroyed() &&
         HasAlloyCameraGrantForDocument(*view, document_id_);
}

bool AlloyCameraAdmission::HasDisplayVideoStream() const {
  auto* frame = GetLiveFrame();
  if (!frame) {
    return false;
  }
  auto* view = WebContents::FromRenderFrameHost(frame);
  return view && !view->IsBeingDestroyed() &&
         HasAlloyDisplayVideoStreamForDocument(*view, document_id_);
}

std::vector<CameraStreamInfo> AlloyCameraAdmission::StreamCandidates(
    base::span<const alloy::capture::CameraCandidate> selection) const {
  const auto catalog = Catalog();
  std::vector<CameraStreamInfo> candidates;
  for (const auto& candidate : selection) {
    const auto entry =
        std::ranges::find(catalog, candidate.id, &CameraCatalogEntry::id);
    if (entry != catalog.end()) {
      candidates.push_back({{}, entry->id, candidate.format, entry->formats});
    }
  }
  return candidates;
}

}  // namespace content
