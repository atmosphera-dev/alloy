// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/alloy_microphone_capture.h"

#include <memory>
#include <utility>

#include "base/check.h"
#include "base/supports_user_data.h"
#include "brave/alloy/guest/capture/browser_microphone_transport.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "content/browser/alloy_camera_capture.h"
#include "content/browser/alloy_display_capture.h"
#include "content/browser/media/media_devices_util.h"
#include "content/browser/renderer_host/media/media_devices_manager.h"
#include "content/browser/renderer_host/media/media_stream_manager.h"
#include "content/public/browser/alloy_capture_view.h"
#include "content/public/browser/alloy_document_state.h"
#include "content/public/browser/browser_task_traits.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/media_stream_request.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "media/base/audio_parameters.h"
#include "services/network/public/mojom/permissions_policy/permissions_policy_feature.mojom.h"
#include "third_party/blink/public/mojom/mediastream/media_devices.mojom.h"
#include "url/origin.h"

namespace content {
using Broker = alloy::capture::MicrophoneBroker;
using CaptureOwner = alloy::capture::CaptureViewOwner;

class AlloyCaptureDocument final : public base::SupportsUserData::Data {
 public:
  AlloyCaptureDocument(base::WeakPtr<WebContents> view,
                       std::shared_ptr<CaptureOwner> owner,
                       scoped_refptr<Broker> broker)
      : view_(std::move(view)),
        owner_(std::move(owner)),
        broker_(std::move(broker)),
        id_(owner_->OpenDocument()) {}
  ~AlloyCaptureDocument() override {
    weak_factory_.InvalidateWeakPtrs();
    // WebContents shuts its frame trees down before WebContentsDestroyed().
    // Close the view first so its captures end as closed, not as documents.
    if (view_ && view_->IsBeingDestroyed()) {
      owner_->CloseView();
    }
    owner_->RetireDocument(id_);
  }

  scoped_refptr<Broker> broker() const { return broker_; }
  Broker::Document id() const { return id_; }
  uint64_t view_id() const { return owner_->view_id(); }
  base::WeakPtr<AlloyCaptureDocument> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }

 private:
  const base::WeakPtr<WebContents> view_;
  const std::shared_ptr<CaptureOwner> owner_;
  const scoped_refptr<Broker> broker_;
  const Broker::Document id_;
  base::WeakPtrFactory<AlloyCaptureDocument> weak_factory_{this};
};

namespace {
const int kCaptureDocumentKey = 0;

uint64_t NextCaptureViewId() {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  static uint64_t next_id = 0;
  CHECK(++next_id);
  return next_id;
}

class CaptureView final : public WebContentsObserver,
                          public WebContentsUserData<CaptureView> {
 public:
  ~CaptureView() override { broker_->Close(); }

  const scoped_refptr<Broker>& broker() const { return broker_; }
  const std::shared_ptr<CaptureOwner>& owner() const { return owner_; }
  alloy::capture::DeviceRequests& requests() { return requests_; }

  void RenderFrameDeleted(RenderFrameHost* frame) override {
    // A renderer can die without destroying its RFH. Retire the canonical
    // capture document here as well as via normal document user-data teardown.
    if (auto owner = AlloyDocumentStateOwner(frame)) {
      owner->RemoveUserData(&kCaptureDocumentKey);
    }
  }

  void WebContentsDestroyed() override {
    owner_->CloseView();
    broker_->Close();
  }

 private:
  friend class WebContentsUserData<CaptureView>;

  explicit CaptureView(WebContents* view)
      : CaptureView(view, NextCaptureViewId(), nullptr) {}

  CaptureView(WebContents* view,
              uint64_t view_id,
              std::shared_ptr<alloy::guest::ViewReferee> referee)
      : WebContentsObserver(view),
        WebContentsUserData<CaptureView>(*view),
        owner_(std::make_shared<CaptureOwner>(
            view_id, referee ? std::move(referee)
                             : std::make_shared<alloy::guest::ViewReferee>(view_id))),
        broker_(base::MakeRefCounted<Broker>(
            owner_, alloy::capture::CreateBrowserMicrophoneTransport())),
        requests_(owner_) {
    requests_.SetMicrophone(broker_->GetWeakPtr());
    catalog_changed_ = broker_->ObserveCatalogChanged(base::BindRepeating(
        [](uint64_t view_id, const std::vector<Broker::Entry>& entries) {
          blink::WebMediaDeviceInfoArray devices;
          devices.reserve(entries.size());
          for (const auto& entry : entries) {
            devices.emplace_back(entry.id, entry.label, entry.id);
          }
          NotifyAlloyMediaDevicesChanged(
              view_id, blink::mojom::MediaDeviceType::kMediaAudioInput,
              std::move(devices));
        },
        owner_->view_id()));
  }

  const std::shared_ptr<CaptureOwner> owner_;
  const scoped_refptr<Broker> broker_;
  alloy::capture::DeviceRequests requests_;
  base::CallbackListSubscription catalog_changed_;
  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

WEB_CONTENTS_USER_DATA_KEY_IMPL(CaptureView);

AlloyCaptureDocument* FindCaptureDocument(base::SupportsUserData& owner) {
  return static_cast<AlloyCaptureDocument*>(
      owner.GetUserData(&kCaptureDocumentKey));
}

base::WeakPtr<AlloyCaptureDocument> AdmitCaptureDocument(
    RenderFrameHost& frame) {
  auto owner = AlloyDocumentStateOwner(&frame);
  auto* view = WebContents::FromRenderFrameHost(&frame);
  if (!owner || !view || view->IsBeingDestroyed() || !frame.IsRenderFrameLive()) {
    return {};
  }
  if (auto* document = FindCaptureDocument(*owner)) {
    return document->GetWeakPtr();
  }
  auto* capture = CaptureView::GetOrCreateForWebContents(view);
  auto entry = std::make_unique<AlloyCaptureDocument>(
      view->GetWeakPtr(), capture->owner(), capture->broker());
  auto weak = entry->GetWeakPtr();
  owner->SetUserData(&kCaptureDocumentKey, std::move(entry));
  return weak;
}

}  // namespace

scoped_refptr<Broker> GetOrCreateAlloyMicrophoneBroker(WebContents& view) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (view.IsBeingDestroyed()) {
    return nullptr;
  }
  return CaptureView::GetOrCreateForWebContents(&view)->broker();
}

std::shared_ptr<CaptureOwner> GetOrCreateAlloyCaptureViewOwner(WebContents& view) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  return view.IsBeingDestroyed()
             ? nullptr
             : CaptureView::GetOrCreateForWebContents(&view)->owner();
}

CaptureOwner::Document GetOrCreateAlloyCaptureDocumentID(RenderFrameHost& frame) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto admission = AdmitCaptureDocument(frame);
  return admission ? admission->id() : 0;
}

CaptureOwner::Document GetAlloyCaptureDocumentID(RenderFrameHost& frame) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto owner = AlloyDocumentStateOwner(&frame);
  auto* document = owner ? FindCaptureDocument(*owner) : nullptr;
  return document ? document->id() : 0;
}

bool HasAlloyCaptureGrantForDocument(RenderFrameHost& frame,
                                     blink::PermissionType permission) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (!frame.IsRenderFrameLive()) {
    return false;
  }
  auto* view = WebContents::FromRenderFrameHost(&frame);
  if (!view || view->IsBeingDestroyed()) {
    return false;
  }
  const uint64_t document = GetAlloyCaptureDocumentID(frame);
  if (!document) {
    return false;
  }
  if (permission == blink::PermissionType::AUDIO_CAPTURE) {
    auto* capture = CaptureView::FromWebContents(view);
    return capture && capture->broker()->HasAnyGrant(document);
  }
  if (permission == blink::PermissionType::VIDEO_CAPTURE) {
    return HasAlloyCameraGrantForDocument(*view, document) ||
           HasAlloyDisplayVideoStreamForDocument(*view, document);
  }
  return false;
}

void NotifyAlloyMediaDevicesChanged(uint64_t view_id,
                                    blink::mojom::MediaDeviceType type,
                                    blink::WebMediaDeviceInfoArray devices) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (!view_id || !BrowserThread::IsThreadInitialized(BrowserThread::IO)) {
    return;
  }
  GetIOThreadTaskRunner({})->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](uint64_t view_id, blink::mojom::MediaDeviceType type,
             blink::WebMediaDeviceInfoArray devices) {
            auto* msm = MediaStreamManager::GetInstance();
            auto* mdm = msm ? msm->media_devices_manager() : nullptr;
            if (mdm) {
              mdm->NotifyAlloyDevicesChanged(view_id, type, std::move(devices));
            }
          },
          view_id, type, std::move(devices)));
}

std::vector<blink::mojom::AudioInputDeviceCapabilitiesPtr>
BuildAlloyAudioInputCapabilities(
    const std::vector<Broker::Entry>& catalog,
    const MediaDeviceSaltAndOrigin& salt_and_origin) {
  std::vector<blink::mojom::AudioInputDeviceCapabilitiesPtr> result;
  result.reserve(catalog.size());
  for (const auto& entry : catalog) {
    const media::AudioParameters params(
        media::AudioParameters::AUDIO_PCM_LOW_LATENCY,
        entry.channels == 1 ? media::ChannelLayoutConfig::Mono()
                            : media::ChannelLayoutConfig::Stereo(),
        alloy::capture::kMicrophoneSampleRate,
        alloy::capture::kMicrophonePacketFrames);
    auto capabilities = blink::mojom::AudioInputDeviceCapabilities::New();
    capabilities->device_id =
        GetHMACForRawMediaDeviceID(salt_and_origin, entry.id);
    capabilities->group_id = GetHMACForRawMediaDeviceID(
        salt_and_origin, entry.id, /*use_group_salt=*/true);
    capabilities->parameters = params;
    capabilities->is_valid = params.IsValid();
    capabilities->channels = params.channels();
    capabilities->sample_rate = params.sample_rate();
    capabilities->latency = params.GetBufferDuration();
    result.push_back(std::move(capabilities));
  }
  return result;
}

void UnbindAlloyCapture(WebContents& view, Broker::Binding binding) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (auto* capture = CaptureView::FromWebContents(&view)) {
    capture->broker()->Unbind(binding);
  }
  UnbindAlloyCamera(view);
  UnbindAlloyDisplay(view);
}

bool RevokeAlloyCaptureGrants(WebContents& view,
                              Broker::Binding binding,
                              uint64_t document,
                              uint32_t kinds) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (!alloy::capture::IsValidCaptureKinds(kinds)) {
    return false;
  }
  auto* capture = CaptureView::FromWebContents(&view);
  if (capture && (kinds & alloy::capture::kCaptureKindMicrophone)) {
    capture->broker()->RevokeGrants(binding, document);
  }
  if (kinds & alloy::capture::kCaptureKindCamera) {
    RevokeAlloyCameraGrants(view, document);
  }
  RevokeAlloyDisplayCapture(view, document, kinds);
  return true;
}

void CloseAlloyCaptureView(WebContents& view) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (auto* capture = CaptureView::FromWebContents(&view)) {
    capture->owner()->CloseView();
  }
}

scoped_refptr<Broker> InstallAlloyGuestMicrophoneBroker(
    WebContents& view,
    uint64_t view_id,
    std::shared_ptr<alloy::guest::ViewReferee> referee) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  CHECK(!CaptureView::FromWebContents(&view));
  CaptureView::CreateForWebContents(&view, view_id, std::move(referee));
  return CaptureView::FromWebContents(&view)->broker();
}

AlloyMicrophoneAdmission::AlloyMicrophoneAdmission(RenderFrameHost& frame)
    : document_(frame.GetWeakDocumentPtr()),
      admission_(AdmitCaptureDocument(frame)),
      view_id_(admission_ ? admission_->view_id() : 0) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
}

AlloyMicrophoneAdmission::AlloyMicrophoneAdmission(
    const AlloyMicrophoneAdmission&) = default;
AlloyMicrophoneAdmission& AlloyMicrophoneAdmission::operator=(
    const AlloyMicrophoneAdmission&) = default;
AlloyMicrophoneAdmission::~AlloyMicrophoneAdmission() = default;

RenderFrameHost* AlloyMicrophoneAdmission::GetLiveFrame() const {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* frame = document_.AsRenderFrameHostIfValid();
  return admission_ && frame && frame->IsActive() && frame->IsRenderFrameLive() &&
                 AlloyDocumentStateAdmitted(frame)
             ? frame
             : nullptr;
}

std::vector<Broker::Entry> AlloyMicrophoneAdmission::Catalog() const {
  return GetLiveFrame() ? admission_->broker()->Catalog()
                        : std::vector<Broker::Entry>();
}

blink::WebMediaDeviceInfoArray AlloyMicrophoneAdmission::Enumerate() const {
  blink::WebMediaDeviceInfoArray devices;
  for (const auto& entry : Catalog()) {
    devices.emplace_back(entry.id, entry.label, entry.id);
  }
  return devices;
}

bool AlloyMicrophoneAdmission::HasConsent(const std::string& id) const {
  return GetLiveFrame() &&
         admission_->broker()->HasConsent(admission_->id(), id);
}

bool AlloyMicrophoneAdmission::HasAnyGrant() const {
  auto* frame = GetLiveFrame();
  return frame &&
         frame->IsFeatureEnabled(
             network::mojom::PermissionsPolicyFeature::kMicrophone) &&
         admission_->broker()->HasAnyGrant(admission_->id());
}

alloy::capture::DeviceRequests* GetOrCreateAlloyDeviceRequests(
    WebContents& view) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  return view.IsBeingDestroyed()
             ? nullptr
             : &CaptureView::GetOrCreateForWebContents(&view)->requests();
}

alloy::capture::DeviceRequests::Releases RequestAlloyDevices(
    RenderFrameHost& frame,
    const MediaStreamRequest& request,
    alloy::capture::DeviceRequests::Candidates candidates,
    alloy::capture::RequestedDevices requested,
    alloy::capture::DeviceRequests::Ready ready) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  using Result = base::expected<alloy::capture::DeviceRequests::Granted,
                                alloy::capture::CaptureStartFailure>;
  auto* view = WebContents::FromRenderFrameHost(&frame);
  auto* requests = view ? GetOrCreateAlloyDeviceRequests(*view) : nullptr;
  const auto document = GetAlloyCaptureDocumentID(frame);
  if (!requests || !document) {
    std::move(ready).Run(
        base::unexpected(alloy::capture::CaptureStartFailure::kNotAllowed));
    return {};
  }
  // The streams reach the page only while its document is still the one
  // that asked.
  auto checked = base::BindOnce(
      [](WeakDocumentPtr document,
         alloy::capture::DeviceRequests::Ready ready, Result result) {
        if (!document.AsRenderFrameHostIfValid()) {
          result = base::unexpected(
              alloy::capture::CaptureStartFailure::kNotAllowed);
        }
        std::move(ready).Run(std::move(result));
      },
      frame.GetWeakDocumentPtr(), std::move(ready));
  alloy::capture::DeviceRequestInfo info;
  info.origin = request.url_origin.Serialize();
  info.embedding_origin =
      frame.GetMainFrame()->GetLastCommittedOrigin().Serialize();
  info.main_frame = !frame.GetParent();
  info.user_gesture = request.user_gesture;
  info.requested = std::move(requested);
  return requests->Request(document, std::move(info), std::move(candidates),
                           std::move(checked));
}

namespace {
Broker* FindMicrophoneBroker(WebContents& view) {
  auto* capture = CaptureView::FromWebContents(&view);
  return capture && !view.IsBeingDestroyed() ? capture->broker().get()
                                             : nullptr;
}
}  // namespace

alloy::capture::AudioWriteResult WriteAlloyMicrophoneAudio(
    WebContents& view,
    uint64_t stream_id,
    const float* interleaved,
    size_t frames,
    base::TimeTicks first_sample,
    uint32_t frames_lost_before) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* broker = FindMicrophoneBroker(view);
  return broker ? broker->WriteAudio(stream_id, interleaved, frames,
                                     first_sample, frames_lost_before)
                : alloy::capture::AudioWriteResult::kEnded;
}

bool EndAlloyMicrophoneStream(WebContents& view, uint64_t stream_id) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* broker = FindMicrophoneBroker(view);
  return broker && broker->EndStream(stream_id);
}

bool SetAlloyMicrophoneMuted(WebContents& view,
                             uint64_t stream_id,
                             bool muted) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* broker = FindMicrophoneBroker(view);
  return broker && broker->SetMuted(stream_id, muted);
}

bool FailAlloyMicrophoneStream(WebContents& view, uint64_t stream_id) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* broker = FindMicrophoneBroker(view);
  return broker && broker->DeviceError(stream_id);
}

}  // namespace content
