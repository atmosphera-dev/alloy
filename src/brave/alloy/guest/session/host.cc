// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/client.h"
#include "brave/alloy/guest/session/supervisor.h"
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/session/action_order.h"
#include "brave/alloy/guest/session/control_queue.h"
#include "brave/alloy/guest/session/extensions.h"
#include "brave/alloy/guest/stream/view.h"
#include "brave/alloy/guest/stream/gpu_recovery.h"
#include "brave/alloy/guest/stream/popup.h"
#include "brave/alloy/guest/integration/native_requests.h"
#include "brave/alloy/guest/integration/dialogs.h"
#include "brave/alloy/guest/integration/menus.h"
#include "brave/alloy/guest/integration/drag.h"
#include "brave/alloy/guest/accessibility/ownership.h"
#include "brave/alloy/guest/certificates/certificate_host.h"
#include "brave/alloy/guest/devtools/devtools_host.h"
#include "brave/alloy/guest/linux_lock/sandbox_preflight.h"
#include "brave/alloy/guest/media/media_host.h"
#include "brave/alloy/guest/media/session_clock.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_camera_host.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/guest_display_host.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/guest_microphone_host.h"
#include "brave/alloy/guest/capture/guest_playout_reference.h"
#include "brave/alloy/guest/capture/browser_microphone_transport.h"
#include "brave/alloy/guest/capture/playout_reference.h"
#include "brave/browser/cosmetic_filters/page_hiding.h"

#include "base/alloy/buildflags.h"
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
#include "brave/alloy/guest/media/diagnostics.h"
#include "content/browser/media/media_internals.h"
#endif

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <limits.h>
#include <map>
#include <memory>
#include <optional>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "base/barrier_closure.h"
#include "base/functional/callback_helpers.h"
#include "base/check.h"
#include "base/files/file_path.h"
#include "base/memory/weak_ptr.h"
#include "base/task/bind_post_task.h"
#include "base/process/alloy_guest_runtime.h"
#include "base/strings/string_number_conversions.h"
#include "base/token.h"
#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"
#include "cef/include/alloy/alloy_request_context.h"
#include "cef/include/cef_client.h"
#include "cef/include/cef_command_line.h"
#include "cef/include/cef_render_handler.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef/browser/alloy/alloy_browser_host_impl.h"
#include "cef/libcef/browser/alloy/alloy_guard_impl.h"
#include "cef/libcef/browser/alloy/alloy_status_impl.h"
#include "cef/libcef/common/api_version_util.h"
#include "cef/libcef/common/net/url_util.h"
#include "content/browser/alloy_camera_capture.h"
#include "content/browser/alloy_display_capture.h"
#include "content/browser/alloy_microphone_capture.h"
#include "ui/gfx/color_space.h"
#include "content/public/browser/alloy_document_identity.h"
#include "content/public/browser/alloy_document_state.h"
#include "content/public/browser/document_user_data.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_discard_reason.h"
#include "content/public/browser/navigation_entry.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/navigation_handle_user_data.h"
#include "content/public/browser/page_navigator.h"
#include "components/input/input_router.h"
#include "components/input/render_widget_host_input_event_router.h"
#include "content/browser/gpu/gpu_process_host.h"
#include "content/browser/renderer_host/navigation_request.h"
#include "content/browser/renderer_host/render_frame_host_impl.h"
#include "content/browser/renderer_host/render_widget_host_impl.h"
#include "content/browser/renderer_host/render_widget_host_view_base.h"
#include "content/browser/web_contents/web_contents_impl.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/render_widget_host_iterator.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "net/http/http_response_headers.h"
#include "net/base/net_errors.h"
#include "url/gurl.h"
#include "url/origin.h"
#include "url/url_constants.h"

namespace alloy::guest {
namespace {
using CertificateLifetime = certificates::CertificateDecisions::Lifetime;
using Emit = std::function<void(Envelope)>;
using BeginDocument = std::function<std::optional<Owner>(uint64_t)>;
using Restart = std::function<std::optional<Owner>()>;
struct PopupClient { uint64_t view; CefRefPtr<CefClient> client; };
using CreatePopup = std::function<std::optional<PopupClient>(Owner, std::string, std::string,
                                                            int, bool, CefRect)>;
using Created = std::function<void(Owner)>;

using GpuHost = content::GpuProcessHost;
using GpuRecovery = stream::GpuRecovery;
GpuRecovery::Service Service(const GpuHost::AlloyGuestService& service) {
  return {service.id, static_cast<int>(service.mode), service.native_pictures};
}
GpuRecovery::Budget CrashBudget(const GpuHost::AlloyGuestService& service) {
  return {service.crash_limit, service.forgiveness};
}

class GpuEpoch final {
 public:
  explicit GpuEpoch(GpuHost::AlloyGuestCrashCallback crash) {
    GpuHost::SetAlloyGuestCrashCallback(std::move(crash));
  }
  ~GpuEpoch() { GpuHost::SetAlloyGuestCrashCallback({}); }
};

// A view knows its native children and injected callbacks, never its session
// consumer. Native navigation/document owners, not URL matching or CEF title
// arrival, bind each callback to the original document.
class NativeView final : public CefClient,
                          public CefAudioHandler,
                          public CefRenderHandler,
                          public CefDisplayHandler,
                         public CefLifeSpanHandler,
                         public content::WebContentsObserver {
 public:
  NativeView(Owner owner, int width, int height, Emit emit,
              BeginDocument begin_document, Restart restart,
              stream::StreamEvent stream_event, stream::SendResource resource,
              integration::NativeRequests::Event integration_event,
              std::function<uint64_t()> clock,
              std::shared_ptr<const media::SessionClock> reference_clock, CreatePopup create_popup,
              Created created, std::function<void(uint64_t)> abort_popup,
              bool pending_popup, std::string gpu_adapter, bool gpu_frames,
              std::function<void()> gpu_pictures_lost, std::function<void(bool)> picture_sent,
              certificates::ViewEvents certificate_events)
      : owner_(owner), emit_(std::move(emit)),
          begin_document_(std::move(begin_document)), restart_(std::move(restart)),
          referee_(std::make_shared<ViewReferee>(owner.view, pending_popup)),
          stream_(owner, width, height, std::move(stream_event),
                  resource, clock,
                  [reference_clock](base::TimeTicks value) { return reference_clock->Map(value); },
                  std::move(gpu_adapter), gpu_frames, std::move(gpu_pictures_lost),
                  std::move(picture_sent), referee_,
                  [this](const std::string& kind, std::function<void()> send) {
                    order_->Dispatch([kind] { return InputRoute(kind); }, std::move(send));
                  }),
          integration_(owner, std::move(integration_event), [this](Owner original) {
            return !closing_ && original == owner_ && DocumentReady();
           }, clock, [this] { return stream_.generation(); },
            [this](Owner original, const stream::InteractionData& action,
                        std::function<void(std::string)> completion, DeliveryCheck admitted) {
               if (!actions_) { completion("rejected:invalid"); return; }
               // Drags stay outside the view's one order, as documented.
               if (action.kind != "edit") {
                 actions_->Dispatch(original, action, std::move(completion), std::move(admitted));
                 return;
               }
               order_->Dispatch([this] { return EditRoute(browser_ ? browser_->GetFocusedFrame() : nullptr); },
                   [this, original, action, completion = std::move(completion), admitted = std::move(admitted)] {
                     actions_->Dispatch(original, action, completion, admitted);
                   });
             }, referee_),
           clock_(std::move(clock)),
           capture_clock_(reference_clock),
           media_(owner, reference_clock,
              [this](Owner original, std::string operation, std::string payload) {
                std::string packed;
                if (PackExtension({Feature::kMedia, 0, std::move(operation), std::move(payload)}, &packed))
                  emit_({Message::kExtensionEvent, {}, 0, original, std::move(packed)});
              }, std::move(resource), [this](bool reset) {
                if (web_contents())
                  if (auto host = AlloyBrowserHostImpl::GetBrowserForContents(web_contents()))
                    host->RefreshAlloyGuestAudioCapture(reset);
              }),
         create_popup_(std::move(create_popup)), created_(std::move(created)),
         abort_popup_(std::move(abort_popup)),
         certificate_events_(std::move(certificate_events)) {
     auto weak = weak_.GetWeakPtr();
     dialogs_ = new integration::Dialogs(
         [weak](content::AlloyGuestIntegrationData data, content::AlloyGuestIntegration::Reply reply) {
           auto* integration = content::AlloyGuestIntegration::Get(weak ? weak->web_contents() : nullptr);
           auto* original = integration ? integration->DialogSource() : nullptr;
           if (!original) { std::move(reply).Run(std::nullopt); return; }
           integration->Request(original, content::AlloyGuestIntegration::Operation::kDialog,
                                std::move(data), std::move(reply));
         }, [weak] { if (weak) weak->SweepIntegration(); });
      menus_ = new integration::Menus([weak] { return weak ? weak->stream_.generation() : 0; },
          [weak](CefRefPtr<CefFrame> frame) { return weak ? weak->EditSent(frame) : [] {}; });
     actions_ = std::make_unique<integration::Actions>(owner,
         [weak](Owner original, uint64_t generation) {
           return weak && !weak->closing_ && weak->DocumentReady() &&
               original == weak->owner_ && generation == weak->stream_.generation();
         },
         [weak](uint64_t document, uint64_t generation, uint64_t surface,
                    int x, int y, bool outside, CefMouseEvent* result) {
           return weak && weak->stream_.Point(document, generation, surface, x, y, outside, result);
         },
         [weak](std::string operation, base::DictValue details) {
           if (weak) weak->integration_.Notify(std::move(operation), std::move(details));
         },
         [weak](CefRefPtr<CefFrame> frame) { return weak ? weak->EditSent(frame) : [] {}; });
   }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefAudioHandler> GetAudioHandler() override { return this; }
  bool GetAudioParameters(CefRefPtr<CefBrowser>, CefAudioParameters& params) override {
    return media_.Parameters(params);
  }
  void OnAudioStreamStarted(CefRefPtr<CefBrowser>, const CefAudioParameters& params,
                            int channels) override { media_.Started(params, channels); }
  void OnAudioStreamPacket(CefRefPtr<CefBrowser>, const float** data, int frames,
                           int64_t) override { media_.Packet(data, frames); }
  void OnAudioStreamStopped(CefRefPtr<CefBrowser>) override { media_.Stopped(); }
  void OnAudioStreamError(CefRefPtr<CefBrowser>, const CefString&) override { media_.Error(); }
  void MediaCall(const Owner& owner, const std::string& operation,
                  const std::string& payload, ProviderReply reply) {
    media_.Call(owner, operation, payload, std::move(reply));
  }
  void MediaRelease(const Owner& owner, const std::string& payload, ProviderReply reply) {
    media_.Release(owner, payload, std::move(reply));
  }
  void CaptureCall(const std::string& operation, const std::string& payload,
                   ProviderReply reply) {
    bool ok = false;
    std::string response;
    if (operation == kCaptureClockOperation && payload.empty()) {
      // The bind's clock reading: the session clock every capture time uses.
      response = std::to_string(capture_clock_->Now());
      ok = true;
    } else if (operation == capture::kMicrophoneCatalog && capture_broker_ && !closing_) {
      if (!capture_provider_) {
        BindMicrophone();
      }
      if (capture_provider_) {
        ok = capture_provider_->SetCatalog(*capture_broker_, capture_binding_, payload);
      }
    } else if (operation == capture::kDeviceConsent && device_requests_) {
      ok = device_requests_->Consent(payload);
    } else if (operation == capture::kMicrophoneFail && capture_provider_) {
      ok = capture_provider_->Fail(payload);
    } else if (operation == capture::kMicrophonePacket && capture_provider_ && !closing_) {
      // The receipt is the credit: the ring slot was copied.
      auto provider = capture_provider_;
      ok = provider->Samples(payload, &response);
    } else if (operation == capture::kMicrophoneStop && capture_provider_ && !closing_) {
      ok = capture_provider_->Stop(payload);
    } else if (operation == capture::kMicrophoneDeviceError && capture_provider_ &&
               !closing_) {
      ok = capture_provider_->DeviceError(payload);
    } else if (operation == capture::kMicrophoneMute && capture_provider_ &&
               !closing_) {
      ok = capture_provider_->Mute(payload);
    } else if (operation == capture::kCaptureRevoke && capture_broker_ &&
               !closing_ && web_contents()) {
      const auto revoke = capture::UnpackCaptureRevoke(payload);
      ok = revoke && content::RevokeAlloyCaptureGrants(
                         *web_contents(), capture_binding_, revoke->document,
                         revoke->kinds);
    } else if (operation == capture::kCaptureUnbind && payload.empty()) {
      // Answered after every bound kind's "-unbound" event (Clarification 8).
      UnbindCapture(base::BindOnce(
          [](ProviderReply reply) { reply(ProviderResult::kOk, {}); },
          std::move(reply)));
      return;
    } else if (operation == capture::kCameraCatalog) {
      ok = BindCamera(payload);
    } else if (operation == capture::kCameraStarted && camera_ && !closing_) {
      ok = camera_->Started(payload);
    } else if (operation == capture::kCameraFail && camera_) {
      ok = camera_->Fail(payload);
    } else if (operation == capture::kCameraMute && camera_ && !closing_) {
      ok = camera_->Mute(payload);
    } else if (operation == capture::kCameraStop && camera_ && !closing_) {
      ok = camera_->Stop(payload);
    } else if (operation == capture::kCameraDeviceError && camera_ && !closing_) {
      ok = camera_->DeviceError(payload);
    } else if (operation == capture::kDisplayBind && payload.empty()) {
      ok = BindDisplay();
    } else if (operation == capture::kDisplayConsent && display_) {
      ok = display_->Consent(payload);
    } else if (operation == capture::kDisplayStarted && display_ && !closing_) {
      ok = display_->Started(payload);
    } else if (operation == capture::kDisplayFail && display_) {
      ok = display_->Fail(payload);
    } else if (operation == capture::kDisplayMute && display_ && !closing_) {
      ok = display_->Mute(payload);
    } else if (operation == capture::kDisplayStop && display_ && !closing_) {
      ok = display_->Stop(payload);
    } else if (operation == capture::kDisplayDeviceError && display_ && !closing_) {
      ok = display_->DeviceError(payload);
    } else if (operation == capture::kPlayoutReferencePacket && reference_host_ &&
               !closing_) {
      // The receipt is the credit: the ring slot was copied.
      ok = reference_host_->Packet(payload, &response);
    } else if (operation == capture::kPlayoutReferenceMark && reference_host_ &&
               !closing_) {
      ok = reference_host_->Mark(payload);
    } else if (operation == capture::kPlayoutReferenceDetach && reference_host_) {
      ok = reference_host_->Detach(payload);
    } else if (operation == capture::kDisplayAudioPacket && display_ && !closing_) {
      // The receipt is the credit: the ring slot was copied.
      auto display = display_;
      ok = display->AudioPacket(payload, &response);
    }
    reply(ok ? ProviderResult::kOk : ProviderResult::kFailed, std::move(response));
  }
  void CaptureResource(const std::string& operation, const std::string& payload,
                       ProviderReply reply, base::ScopedFD fd) {
    if (operation == kDisplayFrameOperation && display_ && !closing_) {
      // The receipt returns the slot only after its bytes were copied.
      display_->Frame(payload, std::move(fd), base::BindOnce(
          [](ProviderReply reply, bool ok, std::string credit) {
            reply(ok ? ProviderResult::kOk : ProviderResult::kFailed,
                  std::move(credit));
          }, std::move(reply)));
      return;
    }
    if (operation == kDisplayAudioRingOperation && display_ && !closing_) {
      // The app's Started answer for a display audio stream, with its ring.
      auto display = display_;
      const bool ok = display->AudioRing(payload, fd);
      reply(ok ? ProviderResult::kOk : ProviderResult::kFailed, {});
      return;
    }
    if (operation == kPlayoutReferenceRingOperation && !closing_) {
      // The binding's playout reference (v3 section 5), with its ring.
      const bool ok = ReferenceHost().Attach(payload, fd);
      reply(ok ? ProviderResult::kOk : ProviderResult::kFailed, {});
      return;
    }
    if (operation == kCameraFrameOperation && camera_ && !closing_) {
      // The receipt returns the slot only after its bytes were copied.
      camera_->Frame(payload, std::move(fd), base::BindOnce(
          [](ProviderReply reply, bool ok, std::string credit) {
            reply(ok ? ProviderResult::kOk : ProviderResult::kFailed,
                  std::move(credit));
          }, std::move(reply)));
      return;
    }
    // The app's Started answer for a microphone stream, with its ring.
    auto provider = capture_provider_;
    const bool ok = !closing_ && provider &&
                    operation == kMicrophoneRingOperation &&
                    provider->MapRing(payload, fd);
    reply(ok ? ProviderResult::kOk : ProviderResult::kRetired, {});
  }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
   CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return menus_; }
  CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return dialogs_; }
  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = stream_.rect();
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType type,
                const RectList&, const void* pixels, int width, int height) override {
    if (!DocumentReady()) return;
    stream_.Paint(type == PET_POPUP ? 1 : 0, pixels, width, height);
  }
  void OnAcceleratedPaint(CefRefPtr<CefBrowser>, PaintElementType type,
                           const RectList&, const CefAcceleratedPaintInfo& info) override {
    if (DocumentReady()) stream_.AcceleratedPaint(type == PET_POPUP ? 1 : 0, info);
  }
  bool CpuBarrierSatisfied(uint64_t epoch) const {
    return referee_->CpuBarrierSatisfied(owner_, stream_.generation(), epoch,
                                         !closing_ && browser_ && stream_.started());
  }
  bool uses_gpu_pictures() const { return stream_.uses_gpu_pictures(); }
  void ArmCpu(uint64_t epoch) { stream_.ArmCpu(epoch); }
  bool SetGpuPictures(bool enabled) {
    if (closing_ || stream_.uses_gpu_pictures() == enabled) return true;
    const auto previous = stream_.generation();
    const bool switched = enabled ? stream_.TryGpuPictures() : stream_.UseCpuPictures();
    if (!switched) return !stream_.started();
    GeometryChanged(previous);
    SyncCapturePreference();
    return true;
  }
  void SyncCapturePreference() {
    if (closing_ || !browser_) return;
    auto host = AlloyBrowserHostImpl::FromBaseChecked(CefBrowserHostBase::FromBrowser(browser_));
    if (host) host->SetAlloyGuestSharedTexture(stream_.uses_gpu_pictures());
  }
  bool GetScreenInfo(CefRefPtr<CefBrowser>, CefScreenInfo& info) override {
    return stream_.Screen(info);
  }
  bool GetScreenPoint(CefRefPtr<CefBrowser>, int x, int y, int& sx, int& sy) override {
    return stream_.ScreenPoint(x, y, sx, sy);
  }
  void StreamCall(const Owner& owner, const std::string& operation,
                  const std::string& payload, ProviderReply reply, DeliveryCheck check = {}) {
    const auto generation = stream_.generation();
    stream_.Call(owner, operation, payload, DocumentReady(), std::move(reply), std::move(check));
    GeometryChanged(generation);
  }
   void StreamRelease(const Owner& owner, const std::string& payload, ProviderReply reply) {
     stream_.Release(owner, payload, std::move(reply));
   }
   void IntegrationCall(const Owner& owner, const std::string& operation,
                          const std::string& payload, ProviderReply reply, DeliveryCheck check = {}) {
     integration_.Call(owner, operation, payload, std::move(reply), std::move(check));
   }
   void SweepIntegration() { integration_.Sweep(); }
  void AccessibilityCall(const Owner& owner, const std::string& operation,
                          const std::string& payload, ProviderReply reply) {
    if (!accessibility_) { reply(ProviderResult::kCancelled, {}); return; }
    accessibility_->Call(owner, operation, payload, std::move(reply));
  }
  void DevToolsCall(const std::string& operation, const std::string& payload,
                    ProviderReply reply) {
    const bool ok = devtools_ && devtools_->Call(operation, payload);
    reply(ok ? ProviderResult::kOk : ProviderResult::kFailed, {});
  }
  void OnPopupShow(CefRefPtr<CefBrowser>, bool visible) override {
    const auto generation = stream_.generation();
    stream_.PopupShow(visible);
    GeometryChanged(generation);
  }
  void OnPopupSize(CefRefPtr<CefBrowser>, const CefRect& rectangle) override {
    const auto generation = stream_.generation();
    stream_.PopupSize(rectangle);
    GeometryChanged(generation);
  }
  bool OnCursorChange(CefRefPtr<CefBrowser>, CefCursorHandle, cef_cursor_type_t type,
                       const CefCursorInfo& info) override { stream_.Cursor(type, info); return true; }
   void OnImeCompositionRangeChanged(CefRefPtr<CefBrowser>, const CefRange& range,
                                      const RectList& bounds) override { stream_.Ime(range, bounds); }
   bool StartDragging(CefRefPtr<CefBrowser>, CefRefPtr<CefDragData> data,
                          DragOperationsMask allowed, int x, int y) override {
     return actions_->StartDragging(data, static_cast<int>(allowed), x, y, stream_.generation());
   }
   void UpdateDragCursor(CefRefPtr<CefBrowser>, DragOperation operation) override {
     actions_->Cursor(static_cast<int>(operation));
   }
   void OnFullscreenModeChange(CefRefPtr<CefBrowser>, bool fullscreen) override {
     if (!closing_ && DocumentReady()) {
       base::DictValue details; details.Set("fullscreen", fullscreen);
       integration_.Notify("fullscreen-changed", std::move(details));
     }
   }
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    browser_ = browser;
    stream_.Bind(browser);
    auto host = AlloyBrowserHostImpl::FromBaseChecked(CefBrowserHostBase::FromBrowser(browser_));
    if (host) host->SetAlloyGuestGpuCaptureFailure(base::BindRepeating(
        [](base::WeakPtr<NativeView> view) {
          if (view && !view->closing_) view->stream_.GpuCaptureFailed();
        }, weak_.GetWeakPtr()));
    SyncCapturePreference();
    actions_->Bind(browser);
    Observe(CefBrowserHostBase::FromBrowser(browser)->GetWebContents());
    if (!closing_ && web_contents()) {
      capture_broker_ = content::InstallAlloyGuestMicrophoneBroker(
          *web_contents(), owner_.view, referee_);
    }
    integration_.Bind(web_contents());
    if (web_contents())
      cosmetic_filters::PageHiding::CreateForWebContents(web_contents(),
          base::BindRepeating(&NativeView::TellHiding, weak_.GetWeakPtr()));
    accessibility_ = std::make_unique<accessibility::Connector>(owner_, browser,
        [this] {
      CefSize pixels;
      const bool valid = stream_.PixelSize(pixels);
      return accessibility::Geometry{stream_.generation(), stream_.scale(),
          valid && !closing_ && DocumentReady(), pixels.width, pixels.height};
    },
        clock_,
        [this](Owner original, std::string operation, std::string payload) {
      std::string packed;
      if (PackExtension({Feature::kAccessibility, 0, std::move(operation), std::move(payload)}, &packed))
        emit_({Message::kExtensionEvent, {}, 0, original, std::move(packed)});
    }, referee_, [this](const std::string& tree, std::function<void()> perform) {
      order_->Dispatch([tree] { return ActionRoute{ActionRoute::Way::kElement, tree}; }, std::move(perform));
    });
    if (!closing_ && web_contents()) {
      devtools_ = std::make_unique<devtools::DevToolsHost>(
          devtools::DevToolsHost::AgentFor(web_contents()),
          base::BindRepeating(&NativeView::DevToolsEvent, weak_.GetWeakPtr()));
    }
    const bool pending_popup = referee_->AwaitingPopupAttachment();
    if (pending_popup) browser_->GetHost()->WasHidden(true);
    if (closing_) { browser_->GetHost()->CloseBrowser(true); return; }
    created_(owner_);
    if (!pending_popup) StartNavigationState();
    // Unlike a newly requested blank view, window.open's initial about:blank
    // is already a scriptable original document (including document.write).
    // Offer its view first, then admit that actual native document through the
    // existing session owner, before a requested popup URL can replace it.
    if (pending_popup && !owner_.document) {
      auto owner = begin_document_(0);
      if (!owner) { Close(true); return; }
      owner_ = *owner;
      page_document_ = owner_.document;
      current_token_ = content::AlloyDocumentNoiseIdentity(web_contents()->GetPrimaryMainFrame());
      emit_({Message::kDocumentStarted, {}, 0, owner_, {}});
      stream_.SetOwner(owner_);
      ForgetActions();
      integration_.SetOwner(owner_);
      actions_->SetOwner(owner_);
      accessibility_->SetOwner(owner_);
      media_.OwnerChanged(owner_, DocumentReady());
    }
  }
   void OnBeforeClose(CefRefPtr<CefBrowser>) override {
     certificate_events_.closed();
     if (devtools_) devtools_->Close();
     integration_.Close();
     actions_->Bind(nullptr);
    CloseCapture();
    Observe(nullptr);
    stream_.Retire();
    if (accessibility_) accessibility_->Retire();
    media_.Retire();
    browser_ = nullptr;
    closed_ = true;
    referee_->Boundary([emit = emit_, owner = owner_] {
      emit({Message::kViewClosed, {}, 0, owner, {}});
    });
  }
  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int popup_id,
                      const CefString& url, const CefString& name, WindowOpenDisposition disposition,
                      bool gesture, const CefPopupFeatures& features, CefWindowInfo& window,
                      CefRefPtr<CefClient>& client, CefBrowserSettings&,
                      CefRefPtr<CefDictionaryValue>&, bool*) override {
    if (closing_ || !stream_.started() || !DocumentReady()) return true;
    const auto rectangle = stream_.rect();
    CefRect bounds(features.xSet ? features.x : 0, features.ySet ? features.y : 0,
                   features.widthSet && features.width > 0 ? features.width : rectangle.width,
                   features.heightSet && features.height > 0 ? features.height : rectangle.height);
    auto child = create_popup_(owner_, url.ToString(), name.ToString(), disposition, gesture, bounds);
    if (!child) return true;
    popup_requests_[popup_id] = child->view;
    window.SetAsWindowless(kNullWindowHandle);
    window.shared_texture_enabled = stream_.uses_gpu_pictures();
    window.external_begin_frame_enabled = false;
    client = child->client;
    return false;
  }
  void OnBeforePopupAborted(CefRefPtr<CefBrowser>, int popup_id) override {
    auto found = popup_requests_.find(popup_id);
    if (found == popup_requests_.end()) return;
    uint64_t id = found->second; popup_requests_.erase(found); abort_popup_(id);
  }
  void ForgetPopup(uint64_t child) {
    std::erase_if(popup_requests_, [child](const auto& value) { return value.second == child; });
  }
  bool AttachWindow(int width, int height, double scale) {
    if (closing_ || !browser_ || !referee_->AwaitingPopupAttachment() ||
        !stream_.InitialGeometry(width, height, scale) || !referee_->AttachPopup()) return false;
    browser_->GetHost()->NotifyScreenInfoChanged(); browser_->GetHost()->WasResized();
    browser_->GetHost()->WasHidden(false);
    emit_({Message::kViewCreated, {}, 0, owner_, {}});
    StartNavigationState();
    if (DocumentReady() && owner_.document && web_contents()) {
      SendTitle();
      if (!web_contents()->IsLoading())
        emit_({Message::kNavigationComplete, {}, 0, owner_, std::to_string(status_)});
    }
    TellHiding();
    return true;
  }
  void Navigate(uint64_t request, const GURL& url) {
    const Owner original{owner_.view, 0, request, owner_.generation};
    if (closing_ || !browser_) {
      emit_({Message::kCancel, {}, 0, original, {}});
      return;
    }
    auto attempt = MakeAttempt(original);
    BeginAttempt(attempt);

    // Use the existing CEF main-frame handoff. The token follows this native
    // request, even if CEF or beforeunload defers it; it never follows a URL.
    content::OpenURLParams params(
        url, content::Referrer(), ::WindowOpenDisposition::kCurrentTab,
        static_cast<ui::PageTransition>(ui::PAGE_TRANSITION_TYPED |
                                        ui::PAGE_TRANSITION_FROM_ADDRESS_BAR),
        /*is_renderer_initiated=*/false);
    params.user_gesture = false;
    CefBrowserHostBase::FromBrowser(browser_)->LoadMainFrameURL(
        params,
        base::BindRepeating(&NativeView::TagRequest, attempt),
        base::BindRepeating([](const std::shared_ptr<NavigationAttempt>& attempt, int status) {
          attempt->Finish(status);
        }, attempt),
        base::BindRepeating([](const std::shared_ptr<NavigationAttempt>& attempt) {
          return LoadStillWanted(attempt->completion);
        }, attempt));
  }
  // |request| is zero only for stop, which ends requests and has none.
  void Control(uint64_t request, NavigationControl control) {
    if (control == NavigationControl::kStop) {
      StopLoading();
      return;
    }
    const Owner original{owner_.view, 0, request, owner_.generation};
    if (closing_ || !web_contents()) {
      emit_({Message::kCancel, {}, 0, original, {}});
      return;
    }
    auto attempt = MakeAttempt(original);
    const bool started = web_contents()->GetController().AlloyNavigateHistory(
        HistoryAction(control), base::BindRepeating(&NativeView::TagRequest, attempt));
    switch (ClassifyNavigationStart(attempt->tagged, started)) {
      case NavigationStart::kMainFrame:
        BeginAttempt(attempt);
        break;
      case NavigationStart::kSubframesOnly:
        BeginAttempt(attempt);
        if (attempt->ClaimStarted()) {
          emit_({Message::kNavigationComplete, {}, 0,
                 {owner_.view, owner_.document, request, owner_.generation}, "0"});
        }
        break;
      case NavigationStart::kNothing:
        // What an earlier command has begun goes on.
        attempt->Finish(net::ERR_ABORTED);
        break;
    }
  }
  bool ReadProtection(const std::string& origin, std::string* response) {
    // The answer promises that every state until now comes first, also one whose
    // report still waits for its turn.
    UpdateNavigationState();
    if (closing_ || !browser_ || origin.find('\0') != std::string::npos)
      return false;
    const auto principal = url::Origin::Create(GURL(origin));
    if (principal.opaque() || !principal.GetURL().SchemeIsHTTPOrHTTPS())
      return false;
    auto* main = web_contents() ? web_contents()->GetPrimaryMainFrame() : nullptr;
    const bool current = main && main->GetLastCommittedOrigin() == principal;
    auto protection = AlloyGetEffectiveProtection(
        browser_->GetHost()->GetRequestContext(), principal.Serialize(),
        current ? browser_ : nullptr, nullptr);
    return protection && PackStatusProtection({
        protection->IsShieldsEnabled(),
        static_cast<uint8_t>(protection->GetAdblockMode()),
        static_cast<uint8_t>(protection->GetFingerprintMode()),
        protection->IsNoscriptEnabled(),
        static_cast<uint8_t>(protection->GetCookieBlocking()),
        protection->IsAdblockDataReady(), protection->HasActiveCustomFilters(),
        static_cast<uint8_t>(protection->GetEmbeddedStateScope()),
    }, response);
  }

  void Close(bool force = false) {
    if (closing_)
      return;
     closing_ = true;
     certificate_events_.closed();
     // The client completes requests ended by close. This only keeps a deferred
     // load from starting.
     if (auto attempt = unstarted_.lock()) attempt->Finish(net::ERR_ABORTED);
     if (devtools_) devtools_->Close();
     CloseCapture();
     integration_.Close();
     actions_->Reset();
    stream_.Retire();
    ForgetActions();
    if (accessibility_) accessibility_->Retire();
    media_.Retire();
    pending_.clear();
    outcome_.Retire();
    current_token_ = {};
    if (browser_)
      browser_->GetHost()->CloseBrowser(force);
    else
      closed_ = true;
  }
  bool closed() const { return closed_; }
  // The app's ID of the document that a request belongs to: of the page in the
  // view, or of the navigation that will replace it.
  uint64_t AskingDocument(bool main_frame) const {
    return main_frame ? owner_.document : page_document_;
  }
  // The page changed or is gone. The referee has retired what was waiting.
  void ForgetActions() { order_->Reset(); edits_.Reset(); }
  void StreamLost(bool document_lost) {
    if (closing_)
      return;
    auto fresh = restart_();
    if (!fresh) {
      Close();
      return;
    }
    owner_ = *fresh;
    if (document_lost) {
      current_token_ = {};
      // Every native DidStart has a matching DidFinish, including crash aborts.
      // Keep its original outcome owner until that completion or explicit
      // supersession; stream retirement must not swallow a requested load.
    }
     integration_.SetOwner(owner_);
     actions_->SetOwner(owner_);
     emit_({Message::kGenerationChanged, {}, 0, owner_, {}});
    stream_.SetOwner(owner_);
    ForgetActions();
    if (accessibility_) accessibility_->SetOwner(owner_);
    media_.OwnerChanged(owner_, DocumentReady());
  }
  void PrimaryMainFrameRenderProcessGone(base::TerminationStatus) override {
    dialogs_->OnResetDialogState(browser_);
    if (!closing_) {
      emit_({Message::kRendererGone, {}, 0, owner_,
             PackLostDocument(std::exchange(page_document_, 0))});
      certificate_events_.document_shown({});
    }
    StreamLost(true);
    // A navigation that still runs may go on in another renderer. It says itself
    // how it ends. This is for a page that came and died before its load ended.
    if (pending_.empty()) CompleteNavigation(ALLOY_GUEST_NAVIGATION_RENDERER_CRASHED);
  }
  void DidStartNavigation(content::NavigationHandle* navigation) override {
    if (closing_ || !navigation->IsInPrimaryMainFrame())
      return;
    auto* tag = NavigationTag::GetForNavigationHandle(*navigation);
    if (navigation->IsSameDocument()) {
      if (tag) tag->document = owner_.document;
      return;
    }
    // The initial blank page has no app navigation owner and cannot supply
    // success for a later requested page.
    if (navigation->GetURL().IsAboutBlank() && !tag && !owner_.document)
      return;
    auto owner = begin_document_(tag ? tag->attempt->request : 0);
    if (!owner) {
      Close();
      return;
    }
    owner_ = *owner;
    current_token_ = {};
    // Explicitly cancel each original pending navigation before admitting the
    // replacement's document event. Do not silently drop old callback owners.
    if (auto original = outcome_.Begin(owner_))
      emit_({Message::kCancel, {}, 0, *original, {}});
    // If supersession already reported a cancellation, native adoption still
    // follows its own document rules, but has no second outcome to publish.
    if (tag && !tag->attempt->ClaimStarted()) outcome_.Retire();
    pending_.clear();
     pending_.emplace(navigation->GetNavigationId(), owner_);
     started_documents_[navigation->GetNavigationId()] = owner_.document;
     integration_.SetOwner(owner_);
     actions_->SetOwner(owner_);
    emit_({Message::kDocumentStarted, {}, 0, owner_, {}});
    stream_.SetOwner(owner_);
    ForgetActions();
    if (accessibility_) accessibility_->SetOwner(owner_);
    media_.OwnerChanged(owner_, DocumentReady());
  }
  void DidFinishNavigation(content::NavigationHandle* navigation) override {
    if (navigation->IsInPrimaryMainFrame()) RestoreTitle();
    if (KeepsDocument(navigation)) SendChangedTitle();
    ShowPage(navigation);
    FinishNavigation(navigation);
    if (navigation->IsInPrimaryMainFrame()) UpdateNavigationState();
    // The page can be one from before, and then it is hidden already.
    TellHiding();
  }
  void DidStartLoading() override { UpdateNavigationState(); }
  void DidStopLoading() override { UpdateNavigationState(); }
  void NavigationListPruned(const content::PrunedDetails&) override { UpdateNavigationState(); }
  void NavigationEntriesDeleted() override { UpdateNavigationState(); }
  void FrameReceivedUserActivation(content::RenderFrameHost*) override {
    // Chromium makes script-added history entries reachable on the first user
    // gesture, right after this call.
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&NativeView::UpdateNavigationState, weak_.GetWeakPtr()));
  }
  // Follows what the view shows, also when a newer navigation has already
  // taken over the view's owner.
  void ShowPage(content::NavigationHandle* navigation) {
    const auto started = started_documents_.extract(navigation->GetNavigationId());
    if (!navigation->IsInPrimaryMainFrame() || navigation->IsSameDocument() ||
        !navigation->HasCommitted())
      return;
    page_document_ = started.empty() ? 0 : started.mapped();
    certificate_events_.document_shown(
        content::AlloyDocumentStateOwner(navigation->GetRenderFrameHost()));
  }
  void FinishNavigation(content::NavigationHandle* navigation) {
    if (!closing_ && navigation->IsInPrimaryMainFrame() && navigation->IsSameDocument()) {
      if (auto* tag = NavigationTag::GetForNavigationHandle(*navigation);
          tag && tag->attempt->ClaimStarted()) {
        const Owner original{owner_.view, tag->document, tag->attempt->request,
                             owner_.generation};
        emit_({Message::kNavigationComplete, {}, 0, original,
               std::to_string(EndStatus(navigation))});
      }
      return;
    }
    auto found = pending_.find(navigation->GetNavigationId());
    if (closing_ || found == pending_.end())
      return;
    const Owner original = found->second;
    pending_.erase(found);
    if (!SameNavigation(original, owner_))
      return;
    // Native document custody outlives the single-use app outcome. A different
    // renderer can commit this navigation after the old primary's crash has
    // already reported its outcome. Adopt it without completing that token twice.
    if (navigation->HasCommitted()) {
      current_token_ = content::AlloyDocumentNoiseIdentity(navigation->GetRenderFrameHost());
    } else {
      // A 204, download or cancelled navigation leaves the previous native
      // document alive. Old session owners stay retired; admit that surviving
      // document only under this latest navigation's fresh owner.
      auto* frame = web_contents() ? web_contents()->GetPrimaryMainFrame() : nullptr;
      if (frame && frame->IsRenderFrameLive())
        current_token_ = content::AlloyDocumentNoiseIdentity(frame);
      if (DocumentReady()) {
        page_document_ = owner_.document;
        browser_->GetHost()->Invalidate(PET_VIEW);
      }
    }
    media_.OwnerChanged(owner_, DocumentReady());
    if (static_cast<content::NavigationRequest*>(navigation)->alloy_begins_again()) {
      // The cached page is gone. The same command loads it anew in a moment.
      outcome_.Retire();
      auto* tag = NavigationTag::GetForNavigationHandle(*navigation);
      tag->attempt->completion = UnstartedCompletion(
          {owner_.view, 0, tag->attempt->request, owner_.generation});
      unstarted_ = tag->attempt;
      return;
    }
    if (!navigation->HasCommitted() || navigation->GetNetErrorCode() != net::OK) {
      CompleteNavigation(EndStatus(navigation));
      return;
    }
    status_ = navigation->GetResponseHeaders()
                  ? navigation->GetResponseHeaders()->response_code() : 0;
    // A restored page is already loaded and never reports DidFinishLoad.
    if (navigation->IsServedFromBackForwardCache()) CompleteLoad(status_);
  }
  void TitleWasSetForMainFrame(content::RenderFrameHost* frame) override {
    auto* entry = web_contents() ? web_contents()->GetController().GetLastCommittedEntry() : nullptr;
    if (entry && frame->IsInPrimaryMainFrame())
      LastTitle::GetOrCreateForCurrentDocument(frame)->title = entry->GetTitle();
    if (Current(frame)) SendTitle();
  }
  void DidFinishLoad(content::RenderFrameHost* frame, const GURL&) override {
    if (Current(frame)) CompleteLoad(status_);
  }
  void DidFailLoad(content::RenderFrameHost* frame, const GURL&, int error) override {
    // For example window.stop(), or Stop() during a slow body.
    if (Current(frame)) CompleteNavigation(error);
  }
 private:
  void DevToolsEvent(std::string operation, std::string payload) {
    std::string packed;
    if (!closing_ && PackExtension({Feature::kDevTools, 0, std::move(operation),
                                    std::move(payload)}, &packed))
      emit_({Message::kExtensionEvent, {}, 0, owner_, std::move(packed)});
  }
  bool CaptureEvent(std::string operation, std::string payload) {
    std::string packed;
    const bool sent =
        !closing_ && PackExtension({Feature::kCapture, 0, operation,
                                    std::move(payload)}, &packed);
    if (sent) {
      emit_({Message::kExtensionEvent, {}, 0, owner_, std::move(packed)});
    }
    // A kind's "-unbound" comes before the answer to the unbind it ends.
    unbind_answers_.Unbound(operation);
    return sent;
  }
  // The microphone and camera hosts share one request forwarder: a request
  // that combines kinds is asked of the app once.
  std::shared_ptr<capture::GuestDeviceRequests> DeviceRequestForwarder() {
    if (!device_requests_) {
      auto weak = weak_.GetWeakPtr();
      device_requests_ = std::make_shared<capture::GuestDeviceRequests>(
          [weak](std::string op, std::string value) {
            return weak && weak->CaptureEvent(std::move(op), std::move(value));
          });
    }
    return device_requests_;
  }
  // One app microphone binding per view. Packets, the app's End() and late
  // failures reach the view's broker by stream ID.
  void BindMicrophone() {
    auto weak = weak_.GetWeakPtr();
    auto broker = capture_broker_;
    capture::GuestMicrophoneHost::Sinks sinks;
    sinks.audio = [broker](uint64_t stream, capture::MicrophonePacket packet) {
      return broker->PushAudio(stream, std::move(packet));
    };
    sinks.mute = [broker](uint64_t stream, bool muted) {
      return broker->SetMuted(stream, muted);
    };
    sinks.stop = [broker](uint64_t stream) { return broker->EndStream(stream); };
    sinks.device_error = [broker](uint64_t stream) {
      return broker->DeviceError(stream);
    };
    sinks.protocol_fault = [broker](uint64_t stream) {
      return broker->ProtocolFault(stream);
    };
    sinks.terminal = [referee = referee_](const ViewReferee::CaptureTerminal& record) {
      referee->ReceiveCaptureTerminal(record);
    };
    capture_provider_ = std::make_shared<capture::GuestMicrophoneHost>(
        capture_clock_,
        [weak](std::string op, std::string value) {
          return weak && weak->CaptureEvent(std::move(op), std::move(value));
        },
        std::move(sinks), DeviceRequestForwarder());
    capture_binding_ = capture_broker_->Bind(capture_provider_);
  }
  // The binding's playout reference feeds the view's AudioService; the
  // view's microphone binding listens to it (v3 section 5).
  capture::GuestPlayoutReferenceHost& ReferenceHost() {
    if (!reference_host_) {
      auto weak = weak_.GetWeakPtr();
      reference_host_ = std::make_unique<capture::GuestPlayoutReferenceHost>(
          capture_clock_,
          capture::GuestPlayoutReferenceHost::Hooks{
              [](int channels) {
                return capture::PlayoutReference::Create(
                    channels, capture::CreateBrowserPlayoutReferenceTransport());
              },
              [weak](scoped_refptr<capture::PlayoutReference> reference) {
                return weak && weak->capture_broker_ && weak->capture_provider_ &&
                       !weak->capture_binding_.is_empty() &&
                       weak->capture_broker_->SetPlayoutReference(
                           weak->capture_binding_, std::move(reference));
              }});
    }
    return *reference_host_;
  }
  // One app camera binding per view, on the same capture owner and referee
  // as the microphone. The broker holds the host until it is unbound. Once
  // bound, a catalog replaces the whole camera list (v3 section 2, row 4).
  bool BindCamera(const std::string& payload) {
    auto catalog = capture::UnpackCameraCatalog(payload);
    if (closing_ || !capture_broker_ || !web_contents() || !catalog) {
      return false;
    }
    if (camera_) {
      return content::SetAlloyCameraCatalog(*web_contents(), std::move(*catalog));
    }
    auto weak = weak_.GetWeakPtr();
    auto host = std::make_shared<capture::GuestCameraHost>(
        capture_clock_,
        [weak](std::string op, std::string value) {
          return weak && weak->CaptureEvent(std::move(op), std::move(value));
        },
        [weak](capture::GuestCameraHost::DeliveredFrame frame) {
          if (!weak || weak->closing_ || !weak->web_contents()) {
            std::move(frame.release).Run();
            return;
          }
          content::DeliverAlloyCameraFrame(
              *weak->web_contents(), frame.stream_id, frame.format, frame.bytes,
              frame.captured,
              capture::ToChromiumColorSpace(frame.format.pixel_format,
                                            frame.color_space),
              std::move(frame.release));
        },
        [weak](uint64_t stream, bool muted) {
          return weak && weak->web_contents() &&
                 content::SetAlloyCameraMuted(*weak->web_contents(), stream, muted);
        },
        [weak](uint64_t stream) {
          return weak && !weak->closing_ && weak->web_contents() &&
                 content::EndAlloyCameraStream(*weak->web_contents(), stream);
        },
        [weak](uint64_t stream) {
          return weak && !weak->closing_ && weak->web_contents() &&
                 content::FailAlloyCameraStream(*weak->web_contents(), stream);
        },
        DeviceRequestForwarder());
    if (!content::BindAlloyGuestCamera(*web_contents(), host, std::move(*catalog))) {
      return false;
    }
    camera_ = std::move(host);
    return true;
  }
  // One app display binding per view, on the same capture owner and referee.
  // Display has no catalog; every request asks the app for a source.
  bool BindDisplay() {
    if (display_ || closing_ || !capture_broker_ || !web_contents()) {
      return false;
    }
    auto weak = weak_.GetWeakPtr();
    auto view = [weak]() -> content::WebContents* {
      return weak && !weak->closing_ ? weak->web_contents() : nullptr;
    };
    capture::GuestDisplayHost::Sinks sinks;
    sinks.frames = [view](capture::GuestCameraHost::DeliveredFrame frame) {
      auto* contents = view();
      if (!contents) {
        std::move(frame.release).Run();
        return;
      }
      content::DeliverAlloyDisplayFrame(
          *contents, frame.stream_id, frame.format, frame.bytes, frame.captured,
          capture::ToChromiumColorSpace(frame.format.pixel_format,
                                        frame.color_space),
          std::move(frame.release));
    };
    sinks.mute = [view](uint64_t stream, bool muted) {
      auto* contents = view();
      return contents && content::SetAlloyDisplayMuted(*contents, stream, muted);
    };
    sinks.stop = [view](uint64_t stream) {
      auto* contents = view();
      return contents && content::EndAlloyDisplayStream(*contents, stream);
    };
    sinks.device_error = [view](uint64_t stream) {
      auto* contents = view();
      return contents && content::FailAlloyDisplayStream(*contents, stream);
    };
    sinks.audio = [view](uint64_t stream, capture::MicrophonePacket packet) {
      auto* contents = view();
      return contents &&
             content::PushAlloyDisplayAudio(*contents, stream, std::move(packet));
    };
    sinks.protocol_fault = [view](uint64_t stream) {
      auto* contents = view();
      return contents && content::AlloyDisplayProtocolFault(*contents, stream);
    };
    sinks.terminal = [referee = referee_](const ViewReferee::CaptureTerminal& record) {
      referee->ReceiveCaptureTerminal(record);
    };
    auto host = std::make_shared<capture::GuestDisplayHost>(
        capture_clock_,
        [weak](std::string op, std::string value) {
          return weak && weak->CaptureEvent(std::move(op), std::move(value));
        },
        std::move(sinks));
    if (!content::BindAlloyGuestDisplay(*web_contents(), host)) {
      return false;
    }
    display_ = std::move(host);
    return true;
  }
  // The app's Unbind() (v3 section 2, row 2): every kind unbinds, and each
  // kind's host sends its own "-unbound" event once its endings were sent.
  // A later catalog or display bind starts a new binding. |answer| runs once
  // every kind bound here sent its "-unbound" event.
  void UnbindCapture(base::OnceClosure answer) {
    if (reference_host_) reference_host_->Retire();
    if (!capture_broker_ || closing_ || !web_contents()) {
      std::move(answer).Run();
      return;
    }
    std::set<std::string, std::less<>> unbound;
    if (capture_provider_ && !capture_binding_.is_empty()) {
      unbound.insert(capture::kMicrophoneUnbound);
    }
    if (camera_) unbound.insert(capture::kCameraUnbound);
    if (display_) unbound.insert(capture::kDisplayUnbound);
    unbind_answers_.Add(std::move(unbound), std::move(answer));
    content::UnbindAlloyCapture(*web_contents(), capture_binding_);
    capture_binding_ = {};
    capture_provider_.reset();
    camera_.reset();
    display_.reset();
  }
  void CloseCapture() {
    if (reference_host_) reference_host_->Retire();
    unbind_answers_.Flush();
    if (capture_broker_) capture_broker_->Close();
    capture_broker_.reset();
    capture_provider_.reset();
    capture_binding_ = {};
    camera_.reset();
    display_.reset();
  }
  // Dropping a deferred CEF closure or a handle before DidStartNavigation is
  // an outcome too. A started handle transfers that duty to NavigationOutcome.
  struct NavigationAttempt {
    NavigationAttempt(uint64_t request, base::OnceCallback<void(int)> completion)
        : request(request), completion(std::move(completion)) {}
    ~NavigationAttempt() { Finish(net::ERR_ABORTED); }
    void Finish(int status) {
      if (completion) std::move(completion).Run(status);
    }
    bool ClaimStarted() {
      if (!completion) return false;
      completion.Reset();
      return true;
    }
    const uint64_t request;
    base::OnceCallback<void(int)> completion;
    // A native main-frame request carries this attempt.
    bool tagged = false;
  };
  // Stays with a page while it is in the cache.
  class LastTitle : public content::DocumentUserData<LastTitle> {
   public:
    std::u16string title;
   private:
    friend DocumentUserData;
    explicit LastTitle(content::RenderFrameHost* frame) : DocumentUserData(frame) {}
    DOCUMENT_USER_DATA_KEY_DECL();
  };
  class NavigationTag : public content::NavigationHandleUserData<NavigationTag> {
   public:
    std::shared_ptr<NavigationAttempt> attempt;
    uint64_t document = 0;
   private:
    friend NavigationHandleUserData;
    NavigationTag(content::NavigationHandle&, std::shared_ptr<NavigationAttempt> attempt)
        : attempt(std::move(attempt)) {}
    NAVIGATION_HANDLE_USER_DATA_KEY_DECL();
  };
  base::OnceCallback<void(int)> UnstartedCompletion(const Owner& original) {
    return base::BindOnce(&NativeView::EmitUnstarted, weak_.GetWeakPtr(), original);
  }
  std::shared_ptr<NavigationAttempt> MakeAttempt(const Owner& original) {
    return std::make_shared<NavigationAttempt>(original.request, UnstartedCompletion(original));
  }
  // One unstarted request at a time: a newer one ends the older one here.
  void BeginAttempt(const std::shared_ptr<NavigationAttempt>& attempt) {
    if (auto earlier = unstarted_.lock()) earlier->Finish(net::ERR_ABORTED);
    unstarted_ = attempt;
  }
  // Chromium can create a second request for one back-forward cache restore.
  // Both share the attempt, so dropping either does not complete it.
  static void TagRequest(const std::shared_ptr<NavigationAttempt>& attempt,
                         content::NavigationHandle& handle) {
    attempt->tagged = true;
    NavigationTag::CreateForNavigationHandle(handle, attempt);
  }
  static content::NavigationController::AlloyHistoryAction HistoryAction(
      NavigationControl control) {
    using Action = content::NavigationController::AlloyHistoryAction;
    switch (control) {
      case NavigationControl::kBack: return Action::kBack;
      case NavigationControl::kForward: return Action::kForward;
      case NavigationControl::kReload: return Action::kReload;
      case NavigationControl::kReloadIgnoreCache: return Action::kReloadBypassingCache;
      case NavigationControl::kStop: break;
    }
    NOTREACHED();
  }
  void StopLoading() {
    if (closing_ || !web_contents()) return;
    if (auto attempt = unstarted_.lock()) attempt->Finish(net::ERR_ABORTED);
    web_contents()->Stop();
    // A stopped page no longer waits for its resources either.
    certificate_events_.stopped();
    CompleteNavigation(net::ERR_ABORTED);
  }
  // The first state follows kViewCreated, so none is sent before this call.
  void StartNavigationState() {
    reports_navigation_state_ = true;
    UpdateNavigationState();
  }
  void UpdateNavigationState() {
    if (!reports_navigation_state_ || closing_ || !web_contents()) return;
    auto& controller = web_contents()->GetController();
    NavigationState state{web_contents()->GetLastCommittedURL().spec(), controller.CanGoBack(),
                          controller.CanGoForward(), web_contents()->IsLoading()};
    std::string payload;
    if (navigation_state_ == state || !PackNavigationState(state, &payload)) return;
    navigation_state_ = std::move(state);
    emit_({Message::kNavigationState, {}, 0, owner_, std::move(payload)});
  }
  void EmitUnstarted(Owner original, int status) {
    if (!closing_) {
      emit_({Message::kNavigationComplete, {}, 0, original, std::to_string(status)});
    }
  }
  void CompleteLoad(int status) {
    // Read the native page title at completed load as well. A title mutation
    // before DidFinishNavigation must not be lost or attributed to blank.
    SendTitle();
    CompleteNavigation(status);
  }
  static int EndStatus(content::NavigationHandle* navigation) {
    return NavigationEndStatus(
        navigation->HasCommitted(),
        navigation->GetNavigationDiscardReason() ==
            content::NavigationDiscardReason::kRenderProcessGone,
        static_cast<int>(navigation->GetNetErrorCode()));
  }
  // A same-document move or a subframe load in the primary page.
  static bool KeepsDocument(content::NavigationHandle* navigation) {
    if (!navigation->HasCommitted()) return false;
    if (navigation->IsInPrimaryMainFrame()) return navigation->IsSameDocument();
    auto* parent = navigation->GetParentFrame();
    return parent && parent->GetMainFrame()->IsInPrimaryMainFrame();
  }
  std::string Title() { return CefString(web_contents()->GetTitle()).ToString(); }
  // Every title goes through here.
  void SendTitle() {
    sent_title_ = SentTitle{owner_.document, Title()};
    emit_({Message::kTitle, {}, 0, owner_, sent_title_->title});
  }
  // A page that comes back from the cache does not say its title again. Its entry
  // in history is a new one if another navigation has removed the old one.
  void RestoreTitle() {
    auto* entry = web_contents()->GetController().GetLastCommittedEntry();
    auto* last = LastTitle::GetForCurrentDocument(web_contents()->GetPrimaryMainFrame());
    if (entry && entry->GetTitle().empty() && last && !last->title.empty())
      web_contents()->UpdateTitleForEntry(entry, last->title);
  }
  // Each history entry stores a title. Moving to an entry brings its title back
  // without a title notification.
  void SendChangedTitle() {
    if (web_contents() && Current(web_contents()->GetPrimaryMainFrame()) &&
        TitleDiffers(sent_title_, owner_.document, Title()))
      SendTitle();
  }
  void CompleteNavigation(int status) {
    if (closing_) return;
    if (auto original = outcome_.Finish(owner_)) {
      status_ = status;
      emit_({Message::kNavigationComplete, {}, 0, *original, std::to_string(status)});
    }
  }
  // Tells the app once for each of its document numbers that the first round of
  // hiding is over, and the stream from when on pictures show the page after it.
  void TellHiding() {
    auto* main = web_contents() ? web_contents()->GetPrimaryMainFrame() : nullptr;
    auto* page = web_contents() ? cosmetic_filters::PageHiding::FromWebContents(web_contents()) : nullptr;
    if (!page || !Current(main) || referee_->AwaitingPopupAttachment()) return;
    // Nobody parses the empty page that a popup begins with.
    const bool empty = static_cast<content::RenderFrameHostImpl*>(main)->is_initial_empty_document();
    if (!empty && !page->IsOver(*main)) return;
    if (std::exchange(hidden_document_, owner_.document) != owner_.document)
      emit_({Message::kAdvertsHidden, {}, 0, owner_, {}});
    if (shown_document_ != owner_.document && (empty || page->IsDrawn(*main))) {
      shown_document_ = owner_.document;
      stream_.AdvertsAreHidden();
    }
  }
  // The widgets of the page: one per renderer that draws a part of it, and an
  // open drop-down list.
  std::vector<content::RenderWidgetHostImpl*> Widgets() {
    std::vector<content::RenderWidgetHostImpl*> widgets;
    if (!web_contents()) return widgets;
    web_contents()->GetPrimaryMainFrame()->ForEachRenderFrameHost([&](content::RenderFrameHost* frame) {
      auto* widget = static_cast<content::RenderWidgetHostImpl*>(frame->GetRenderWidgetHost());
      if (widget && frame->IsRenderFrameLive() && std::ranges::find(widgets, widget) == widgets.end())
        widgets.push_back(widget);
    });
    const auto all = content::RenderWidgetHost::GetRenderWidgetHosts();
    while (auto* host = all->GetNextHost()) {
      auto* widget = static_cast<content::RenderWidgetHostImpl*>(host);
      auto* view = static_cast<content::RenderWidgetHostViewBase*>(widget->GetView());
      if (view && widget->delegate() == static_cast<content::WebContentsImpl*>(web_contents()) &&
          view->GetWidgetType() == content::WidgetType::kPopup)
        widgets.push_back(widget);
    }
    return widgets;
  }
  static ActionRoute InputRoute(const std::string& kind) {
    const bool pointer = kind == "pointer" || kind == "wheel" || kind == "touch" || kind == "capture-lost";
    return {ActionRoute::Way::kInput, InputPart(pointer)};
  }
  static ActionRoute EditRoute(CefRefPtr<CefFrame> frame) {
    return {ActionRoute::Way::kEdit, frame ? frame->GetIdentifier().ToString() : std::string()};
  }
  std::function<void()> EditSent(CefRefPtr<CefFrame> frame) {
    const auto route = EditRoute(frame);
    order_->Sent(route);
    return edits_.Sent(route.target);
  }
  Question Settle(const ActionRoute& route, const ActionRoute& next, std::function<void()> settled) {
    switch (route.way) {
      case ActionRoute::Way::kInput: return SettleInput(next, std::move(settled));
      case ActionRoute::Way::kElement:
        if (accessibility_) return accessibility_->WhenPerformed(route.target, std::move(settled));
        settled();
        return {};
      case ActionRoute::Way::kEdit: return edits_.WhenAnswered(route.target, std::move(settled));
    }
  }
  // Pointer events can wait in the browser for the widget they hit, also in a
  // page with one widget: the browser keeps earlier pages. This question queues
  // behind them. It is answered at once when there are none. Neither it nor a ping
  // can be taken back, so they only know |Settled| weakly.
  using Settled = std::weak_ptr<const std::function<void()>>;
  static void Run(const Settled& settled) { if (const auto held = settled.lock()) (*held)(); }
  Question SettleInput(const ActionRoute& next, std::function<void()> settled) {
    const auto held = std::make_shared<const std::function<void()>>(std::move(settled));
    AskInput(next, held);
    return Question(base::DoNothingWithBoundArgs(held));
  }
  void AskInput(const ActionRoute& next, const Settled& settled) {
    auto sent = base::BindOnce([](base::WeakPtr<NativeView> view, ActionRoute next, Settled settled) {
      if (view) view->SettleSentInput(next, settled);
    }, weak_.GetWeakPtr(), next, settled);
    auto* contents = static_cast<content::WebContentsImpl*>(web_contents());
    auto* root = contents ? static_cast<content::RenderWidgetHostViewBase*>(contents->GetRenderWidgetHostView()) : nullptr;
    auto* router = contents ? contents->GetInputEventRouter() : nullptr;
    if (!root || !router) { std::move(sent).Run(); return; }
    router->GetRenderWidgetHostAtPointAsynchronously(root, gfx::PointF(), base::BindOnce(
        [](base::OnceClosure sent, base::WeakPtr<input::RenderWidgetHostViewInput>,
           std::optional<gfx::PointF>) { std::move(sent).Run(); }, std::move(sent)));
  }
  // A ping queues behind all input that the widget's main thread still has.
  void SettleSentInput(const ActionRoute& next, const Settled& settled) {
    if (settled.expired()) return;  // The question was dropped.
    const auto widgets = Widgets();
    const bool queued = std::ranges::any_of(widgets, [](auto* widget) {
      return widget->input_router()->HasPendingEvents();
    });
    if (!PageMustHandleInput(next, widgets.size(), queued)) { Run(settled); return; }
    // What is queued now leaves after this ping, so it needs another one.
    auto answered = queued ? base::BindPostTaskToCurrentDefault(base::BindOnce(
        [](base::WeakPtr<NativeView> view, ActionRoute next, Settled settled) {
          if (view) view->SettleSentInput(next, settled);
        }, weak_.GetWeakPtr(), next, settled))
        : base::BindOnce([](Settled settled) { Run(settled); }, settled);
    const auto all = base::BarrierClosure(widgets.size(), std::move(answered));
    for (auto* widget : widgets)
      widget->GetWidgetInputHandler()->PingMainThread(mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::OnceClosure(all)));
  }
  void GeometryChanged(uint64_t previous) {
    if (stream_.generation() == previous) return;
    order_->DropWaiting();
    actions_->Reset();
    if (accessibility_) accessibility_->GeometryChanged();
    integration_.Sweep();
  }
  bool DocumentReady() const {
    auto* frame = web_contents() ? web_contents()->GetPrimaryMainFrame() : nullptr;
    return !owner_.document || (frame && !current_token_.is_zero() &&
        content::AlloyDocumentNoiseIdentity(frame) == current_token_);
  }
  bool Current(content::RenderFrameHost* frame) const {
    return !closing_ && web_contents() && frame && frame->IsInPrimaryMainFrame() &&
           owner_.document && !current_token_.is_zero() &&
           content::AlloyDocumentNoiseIdentity(frame) == current_token_;
  }
  Owner owner_;
  const Emit emit_;
  const BeginDocument begin_document_;
  const Restart restart_;
  CefRefPtr<CefBrowser> browser_;
  base::Token current_token_;
  std::map<int64_t, Owner> pending_;
  // The app's document IDs of the navigations that still run, and of the page
  // in the view. The page keeps its ID while a navigation waits to replace it.
  std::map<int64_t, uint64_t> started_documents_;
  uint64_t page_document_ = 0;
  // The last documents of which the app and the stream know that the first
  // round of hiding is over.
  uint64_t hidden_document_ = 0, shown_document_ = 0;
  NavigationOutcome outcome_;
  std::weak_ptr<NavigationAttempt> unstarted_;
  int status_ = 0;
  bool reports_navigation_state_ = false;
  std::optional<NavigationState> navigation_state_;
  std::optional<SentTitle> sent_title_;
  bool closing_ = false;
  bool closed_ = false;
  const std::shared_ptr<ViewReferee> referee_;
  const std::shared_ptr<ActionOrder> order_ = std::make_shared<ActionOrder>(
      [this](const ActionRoute& route, const ActionRoute& next, std::function<void()> settled) {
        return Settle(route, next, std::move(settled));
      });
  UnansweredActions edits_;
  stream::View stream_;
  integration::NativeRequests integration_;
  CefRefPtr<integration::Menus> menus_;
  CefRefPtr<integration::Dialogs> dialogs_;
  std::unique_ptr<integration::Actions> actions_;
  const std::function<uint64_t()> clock_;
  const std::shared_ptr<const media::SessionClock> capture_clock_;
  scoped_refptr<capture::MicrophoneBroker> capture_broker_;
  capture::MicrophoneBroker::Binding capture_binding_;
  std::shared_ptr<capture::GuestMicrophoneHost> capture_provider_;
  std::shared_ptr<capture::GuestCameraHost> camera_;
  std::shared_ptr<capture::GuestDeviceRequests> device_requests_;
  std::shared_ptr<capture::GuestDisplayHost> display_;
  std::unique_ptr<capture::GuestPlayoutReferenceHost> reference_host_;
  // The app's unbinds, answered after their kinds' "-unbound" events.
  capture::CaptureUnbindAnswers unbind_answers_;
  std::unique_ptr<accessibility::Connector> accessibility_;
  std::unique_ptr<devtools::DevToolsHost> devtools_;
  media::Host media_;
  const CreatePopup create_popup_;
  const Created created_;
  const std::function<void(uint64_t)> abort_popup_;
  const certificates::ViewEvents certificate_events_;
   std::map<int, uint64_t> popup_requests_;
   base::WeakPtrFactory<NativeView> weak_{this};
  IMPLEMENT_REFCOUNTING(NativeView);
};
DOCUMENT_USER_DATA_KEY_IMPL(NativeView::LastTitle);
NAVIGATION_HANDLE_USER_DATA_KEY_IMPL(NativeView::NavigationTag);

class GuardHost {
 public:
  GuardHost(const CefRefPtr<CefRequestContext>& context, Emit emit)
      : context_(context), emit_(std::move(emit)) {}

  void Call(const Owner&, const std::string& operation, const std::string& payload,
            ProviderReply reply) {
    std::string response;
    const bool ok = Dispatch(operation, payload, &response);
    reply(ok ? ProviderResult::kOk : ProviderResult::kFailed,
          std::move(response));
  }

  void Clear() {
    if (context_ && subscribed_)
      alloy::guard::ObserveBlockEvents(context_, {});
    subscribed_ = false;
    consumed_.Reset();
  }

 private:
  bool Dispatch(const std::string& operation, const std::string& payload,
                std::string* response) {
    if (operation == kGetGuardTraffic)
      return payload.empty() && GetTraffic(response);
    if (operation == kSetGuardTraffic)
      return SetTraffic(payload);
    if (operation == kSetGuardAdblockMode)
      return SetAdblockMode(payload);
    if (operation == kSetGuardPolicy)
      return SetPolicy(payload);
    if (operation == kObserveGuardEvents)
      return Observe(payload);
    if (operation == kConsumeGuardBlockEvent)
      return Acknowledge(payload);
    return false;
  }

  bool GetTraffic(std::string* response) {
    GuardTrafficSettings snapshot;
    for (size_t index = 0; index < snapshot.size(); ++index) {
      auto state = AlloyGetTrafficSetting(
          context_, static_cast<alloy_traffic_setting_t>(index));
      if (!state)
        return false;
      snapshot[index] = {state->IsEnabled(), state->IsManaged(),
                         state->IsUserModifiable()};
    }
    return PackGuardTrafficSettings(snapshot, response);
  }

  bool SetTraffic(const std::string& payload) {
    std::vector<std::string> fields;
    uint64_t setting = 0;
    if (!UnpackFields(payload, 2, &fields) ||
        !ParseUnsigned(fields[0], &setting) ||
        setting >= GuardTrafficSettings{}.size() ||
        (fields[1] != "0" && fields[1] != "1")) {
      return false;
    }
    return AlloySetTrafficSetting(context_,
                                  static_cast<alloy_traffic_setting_t>(setting),
                                  fields[1] == "1");
  }

  bool SetAdblockMode(const std::string& payload) {
    uint64_t mode = 0;
    return ParseUnsigned(payload, &mode) && mode <= ALLOY_ADBLOCK_ALLOW &&
           AlloySetAdblockMode(context_, static_cast<alloy_adblock_mode_t>(mode));
  }

  bool SetPolicy(const std::string& payload) {
    GuardParentalPolicy value;
    if (!UnpackGuardParentalPolicy(payload, &value))
      return false;
    if (!value.denied_classes && value.denied_hosts.empty())
      return AlloySetParentalPolicy(context_, nullptr);
    const std::vector<CefString> hosts(value.denied_hosts.begin(),
                                       value.denied_hosts.end());
    auto policy = AlloyCreateParentalPolicy(value.denied_classes, hosts);
    return policy && AlloySetParentalPolicy(context_, std::move(policy));
  }

  bool Observe(const std::string& payload) {
    uint64_t subscription = 0;
    if (!ParseUnsigned(payload, &subscription) ||
        (subscription && subscription <= last_subscription_)) {
      return false;
    }
    Clear();
    if (!subscription)
      return true;
    last_subscription_ = subscription;
    subscribed_ = alloy::guard::ObserveBlockEvents(
        context_, base::BindRepeating(&GuardHost::OnEvent,
                                      weak_factory_.GetWeakPtr(), subscription));
    return subscribed_;
  }

  void OnEvent(uint64_t subscription,
               CefRefPtr<AlloyBlockEvent> event,
               base::OnceClosure consumed) {
    CHECK(!consumed_);
    CHECK_LT(delivery_, std::numeric_limits<uint64_t>::max());
    std::string body;
    std::string payload;
    CHECK(PackGuardBlockEvent(
        {subscription, ++delivery_, static_cast<uint32_t>(event->GetTrafficClass()),
         static_cast<uint32_t>(event->GetReason()), event->GetUrlOrHost().ToString(),
         event->GetEntryPoint().ToString(), event->GetDroppedBefore(),
         event->GetViewId(), event->GetDocumentId()},
        &body));
    CHECK(PackExtension({Feature::kGuard, 0, kGuardBlockEvent, std::move(body)},
                        &payload));
    consumed_ = std::move(consumed);
    emit_({Message::kExtensionEvent, {}, 0, {}, std::move(payload)});
  }

  bool Acknowledge(const std::string& payload) {
    uint64_t delivery = 0;
    if (!ParseUnsigned(payload, &delivery) || !delivery || delivery > delivery_)
      return false;
    // A replacement may have retired a previously emitted event before its
    // acknowledgement arrived. It must not release a later delivery.
    if (delivery == delivery_ && consumed_)
      std::move(consumed_).Run();
    return true;
  }

  // RunBrowser owns the context pointer and clears the Guard observer before
  // releasing that context. No observer callback retains the guest process.
  const CefRefPtr<CefRequestContext>& context_;
  const Emit emit_;
  bool subscribed_ = false;
  uint64_t last_subscription_ = 0;
  uint64_t delivery_ = 0;
  base::OnceClosure consumed_;
  base::WeakPtrFactory<GuardHost> weak_factory_{this};
};

class StatusHost {
 public:
  StatusHost(const CefRefPtr<CefRequestContext>& context, Emit emit)
      : context_(context), emit_(std::move(emit)) {}

  void Call(const std::string& operation, const std::string& payload,
            ProviderReply reply) {
    std::string response;
    const bool ok = Dispatch(operation, payload, &response);
    reply(ok ? ProviderResult::kOk : ProviderResult::kFailed,
          std::move(response));
  }

  void Clear() {
    weak_factory_.InvalidateWeakPtrs();
    if (subscribed_)
      status::ObserveReadiness(context_, {});
    subscribed_ = false;
  }

 private:
  bool Dispatch(const std::string& operation, const std::string& payload,
                std::string* response) {
    if (operation == kGetStatusReadiness) {
      auto data = payload.empty() ? status::ReadReadiness(context_) : std::nullopt;
      return data && PackStatusReadiness(0, *data, response);
    }
    if (operation != kObserveStatusReadiness)
      return false;
    uint64_t subscription = 0;
    if (!ParseUnsigned(payload, &subscription) ||
        (subscription && subscription <= last_subscription_))
      return false;
    Clear();
    if (!subscription)
      return true;
    last_subscription_ = subscription;
    subscribed_ = status::ObserveReadiness(
        context_, base::BindRepeating(&StatusHost::OnChanged,
                                       weak_factory_.GetWeakPtr(), subscription));
    return subscribed_;
  }

  void OnChanged(uint64_t subscription, status::DataReadinessSnapshot data) {
    std::string body;
    std::string payload;
    if (PackStatusReadiness(subscription, data, &body) &&
        PackExtension({Feature::kStatus, 0, kStatusReadinessChanged,
                       std::move(body)}, &payload)) {
      emit_({Message::kExtensionEvent, {}, 0, {}, std::move(payload)});
    }
  }

  const CefRefPtr<CefRequestContext>& context_;
  const Emit emit_;
  bool subscribed_ = false;
  uint64_t last_subscription_ = 0;
  base::WeakPtrFactory<StatusHost> weak_factory_{this};
};

class ContextReady final : public CefRequestContextHandler {
 public:
  explicit ContextReady(std::shared_ptr<bool> ready) : ready_(std::move(ready)) {}
  void OnRequestContextInitialized(CefRefPtr<CefRequestContext>) override { *ready_ = true; }
 private:
  const std::shared_ptr<bool> ready_;
  IMPLEMENT_REFCOUNTING(ContextReady);
};

class HostApp final : public CefApp, public CefBrowserProcessHandler {
 public:
  HostApp(Settings settings, StartupCompositor startup_compositor, std::shared_ptr<bool> ready)
      : settings_(std::move(settings)), startup_compositor_(startup_compositor), ready_(std::move(ready)) {}
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  void OnContextInitialized() override { *ready_ = true; }
  void OnBeforeCommandLineProcessing(const CefString& process,
                                      CefRefPtr<CefCommandLine> command) override {
    // No guest display service. The GPU child uses the same selected node.
    command->AppendSwitchWithValue("ozone-platform", "headless");
    if (startup_compositor_ == StartupCompositor::kGpu) {
      command->AppendSwitchWithValue("use-gl", "angle");
      command->AppendSwitchWithValue("use-angle", "gles-egl");
      command->AppendSwitchWithValue("alloy-headless-render-node", settings_.gpu_adapter);
      command->AppendSwitch("enable-native-gpu-memory-buffers");
      command->AppendSwitch("disable-accelerated-video-decode");
      command->AppendSwitch("disable-accelerated-video-encode");
    } else {
      command->AppendSwitch("disable-gpu-compositing");
      command->AppendSwitchWithValue("use-gl", "angle");
      command->AppendSwitchWithValue("use-angle", "swiftshader");
    }
    command->AppendSwitch("disable-breakpad");
    // The browser and Blink both drop input while they hold back a page's first
    // picture, so that nobody clicks on something unseen. An action here names
    // its document and geometry, so an old one is retired already, and a new one
    // must not be lost.
    command->AppendSwitch("allow-pre-commit-input");
    // The app decides what its views load. Chromium's own reload of an error
    // page drops an app navigation that comes just before it.
    command->AppendSwitch("disable-auto-reload");
    // Brave disables this native web API by default. The dedicated guest has
    // app-owned external-file adapters; ordinary in-process apps stay unchanged.
    auto features = command->GetSwitchValue("enable-features").ToString();
    if (!features.empty()) features += ",";
    command->AppendSwitchWithValue("enable-features", features + "FileSystemAccessAPI");
    // Chromium's pathname shared-memory fallback must use the verified RAM
    // TMPDIR, not the ambient /dev/shm hierarchy outside this session's root.
    command->AppendSwitch("disable-dev-shm-usage");
    if (!settings_.data_directory.empty())
      command->AppendSwitchWithValue("alloy-data-dir", settings_.data_directory);
  }
 private:
  const Settings settings_;
  const StartupCompositor startup_compositor_;
  const std::shared_ptr<bool> ready_;
  IMPLEMENT_REFCOUNTING(HostApp);
};

// A missing native sandbox is reported without initializing CEF. This session
// never becomes ACTIVE, even if the app requested developmental enforcement.
// The existing report and lifecycle route carries the unavailable reason; no
// second extension dispatcher or weaker retry is introduced.
int UnavailableBrowser(Peer& peer, const std::string& reason) {
  std::string payload;
  if (!PackFields({"unavailable", "{\"before_engine\":true,\"native_sandbox\":\"unavailable\"}",
        "verified-tmpfs", "{\"route\":\"unavailable\",\"setuid_helper\":\"disabled\"}",
        reason, "1", "1", "1", "0"}, &payload) ||
      !peer.Send(ALLOY_GUEST_CONTROL_FD, {Message::kPrepared, {}, 0, {}, std::move(payload)}))
    return 125;
  Envelope request;
  if (!peer.Receive(ALLOY_GUEST_CONTROL_FD, &request)) return 125;
  if (request.message == Message::kClose) {
    return peer.Send(ALLOY_GUEST_CONTROL_FD, {Message::kClosed, {}, 0, {}, {}}) ? 0 : 125;
  }
  peer.Send(ALLOY_GUEST_CONTROL_FD, {Message::kFailure, {}, 0, {}, reason});
  return 125;
}

int RunBrowser(const CefMainArgs& args) {
  Envelope hello;
  if (!ReceiveEnvelope(ALLOY_GUEST_CONTROL_FD, &hello) ||
      hello.message != Message::kHello || hello.sequence != 1 ||
      hello.owner != Owner{})
    return 125;
  Peer peer(hello.session, 1);
  std::vector<std::string> fields;
  Settings settings;
  if (!UnpackFields(hello.payload, 11, &fields) ||
      fields[0] != BuildIdentity() || fields[1] != ApiIdentity()) {
    peer.Send(ALLOY_GUEST_CONTROL_FD, {Message::kFailure, {}, 0, {}, "incompatible"});
    return 125;
  }
  settings.mode = fields[2];
  settings.network = fields[3];
  settings.developmental = fields[5] == "1";
  settings.data_directory = fields[6];
  settings.gpu_adapter = fields[8];
  settings.gpu_frames = fields[10] == "1";
  const std::string& diagnostic_request = fields[9];
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
  const bool media_diagnostics = diagnostic_request == media::kDiagnosticToken;
  if (!diagnostic_request.empty() && !media_diagnostics)
    return 125;
#else
  if (!diagnostic_request.empty())
    return 125;
#endif
  uint64_t supported_features = 0;
  if ((fields[5] != "0" && fields[5] != "1") ||
      (fields[10] != "0" && fields[10] != "1") ||
      !ParseProtection(fields[4], &settings.required) || !ValidateSettings(settings) ||
      !base::StringToUint64(fields[7], &supported_features) ||
      (supported_features & ~kKnownFeatures))
    return 125;
  struct alloy_guest_bootstrap_facts facts = {};
  const bool developmental = settings.developmental && settings.required == Protection::kUnavailable;
  const std::string requested_node = settings.gpu_frames ? settings.gpu_adapter : std::string();
  if (pread(ALLOY_GUEST_FACTS_FD, &facts, sizeof(facts), 0) != sizeof(facts) ||
      facts.magic != ALLOY_GUEST_FACTS_MAGIC || facts.process != getpid() ||
      !facts.before_engine || !facts.handles_closed ||
      facts.developmental_unavailable != static_cast<unsigned int>(developmental) ||
      strnlen(facts.gpu_adapter, sizeof(facts.gpu_adapter)) == sizeof(facts.gpu_adapter) ||
      requested_node != facts.gpu_adapter || facts.gpu_granted > 1 ||
      (facts.gpu_granted && (developmental || requested_node.empty())) ||
      fcntl(ALLOY_GUEST_LIVENESS_FD, F_GETOWN) != getpid())
    return 125;
  const char* scratch = getenv("ALLOY_GUEST_CEF_ROOT");
  const char* lock_abi = getenv("ALLOY_GUEST_LOCK_ABI");
  int abi = 0;
  if (!scratch || !lock_abi || !base::StringToInt(lock_abi, &abi) ||
      (developmental ? abi != 0 : abi < 3) ||
      prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1)
    return 125;
  const std::string unavailable = LinuxUserNamespaceUnavailableReason();
  if (!unavailable.empty()) return UnavailableBrowser(peer, unavailable);
  const bool node_usable = !requested_node.empty() &&
      (facts.gpu_granted || developmental) && !access(requested_node.c_str(), R_OK | W_OK);
  settings.gpu_frames = node_usable && media::ProbeNativeGpuCopier(requested_node);
  // Capture preflight and live loss can revoke GPU pictures, but they cannot
  // change Chromium's launch-time display compositor.
  const auto startup_compositor = settings.gpu_frames ? StartupCompositor::kGpu
                                                      : StartupCompositor::kSoftware;
  CefSettings cef_settings;
  cef_settings.windowless_rendering_enabled = true;
  cef_settings.log_severity = LOGSEVERITY_DISABLE;
  CefString(&cef_settings.root_cache_path) = scratch;
  CefString(&cef_settings.browser_subprocess_path) = BundledBootstrap();
  auto global_ready = std::make_shared<bool>(false);
  auto context_ready = std::make_shared<bool>(false);
  CefRefPtr<HostApp> app = new HostApp(settings, startup_compositor, global_ready);
  if (!CefInitialize(args, cef_settings, app, nullptr))
    return 125;
  CefRefPtr<CefRequestContext> context;
  if (fcntl(ALLOY_GUEST_CONTROL_FD, F_SETFL, O_NONBLOCK)) {
    context = nullptr;
    CefShutdown();
    return 125;
  }
  Session session;
  auto reference_clock = std::make_shared<const media::SessionClock>();
  auto clock = [reference_clock] { return reference_clock->Now(); };
  stream::ResourceLane resources(ALLOY_GUEST_RESOURCE_FD, hello.session);
  std::map<uint64_t, CefRefPtr<NativeView>> views;
  std::unique_ptr<stream::Popups> popups;
  auto runner = base::SingleThreadTaskRunner::GetCurrentDefault();
  Providers providers([&session](const Owner& owner) { return session.Owns(owner); },
      [&session](uint64_t view) { return session.Find(view); },
      [runner](std::function<void()> task) {
    runner->PostTask(FROM_HERE, base::BindOnce(
        [](std::function<void()> callback) { callback(); }, std::move(task)));
  });
  auto stream_provider = StreamProvider(
      [&views, &popups](const Owner& owner, const std::string& operation,
                const std::string& payload, ProviderReply reply) {
    if (popups && popups->Call(owner, operation, payload, reply)) return;
    auto found = views.find(owner.view);
    if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
    found->second->StreamCall(owner, operation, payload, std::move(reply));
  });
  stream_provider.guarded_call = [&views](const Owner& owner, const std::string& operation,
          const std::string& payload, ProviderReply reply, DeliveryCheck check) {
    auto found = views.find(owner.view);
    if (found == views.end()) { reply(ProviderResult::kRetired, {}); return; }
    found->second->StreamCall(owner, operation, payload, std::move(reply), std::move(check));
  };
  stream_provider.release = [&views](const Owner& owner, const std::string&,
                                     const std::string& payload, ProviderReply reply) {
    auto found = views.find(owner.view);
    if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
    found->second->StreamRelease(owner, payload, std::move(reply));
  };
  providers.Install(Feature::kStream, std::move(stream_provider));
   auto integration_provider = IntegrationProvider(
       [&views](const Owner& owner, const std::string& operation,
                   const std::string& payload, ProviderReply reply) {
     auto found = views.find(owner.view);
     if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
     found->second->IntegrationCall(owner, operation, payload, std::move(reply));
   });
   integration_provider.guarded_call = [&views](const Owner& owner, const std::string& operation,
         const std::string& payload, ProviderReply reply, DeliveryCheck check) {
     auto found = views.find(owner.view);
     if (found == views.end()) { reply(ProviderResult::kRetired, {}); return; }
     found->second->IntegrationCall(owner, operation, payload, std::move(reply), std::move(check));
   };
   providers.Install(Feature::kIntegration, std::move(integration_provider));
  providers.Install(Feature::kAccessibility, AccessibilityProvider(
      [&views](const Owner& owner, const std::string& operation,
                 const std::string& payload, ProviderReply reply) {
    auto found = views.find(owner.view);
    if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
    found->second->AccessibilityCall(owner, operation, payload, std::move(reply));
  }));
  providers.Install(Feature::kDevTools, DevToolsProvider(
      [&views](const Owner& owner, const std::string& operation,
               const std::string& payload, ProviderReply reply) {
    auto found = views.find(owner.view);
    if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
    found->second->DevToolsCall(operation, payload, std::move(reply));
  }));
  auto media_provider = MediaProvider(
      [&views](Owner owner, const std::string& operation, const std::string& payload,
                 ProviderReply reply) {
        auto found = views.find(owner.view);
        if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
        found->second->MediaCall(owner, operation, payload, std::move(reply));
      });
  media_provider.release = [&views](Owner owner, const std::string&,
                                    const std::string& payload, ProviderReply reply) {
    auto found = views.find(owner.view);
    if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
    found->second->MediaRelease(owner, payload, std::move(reply));
  };
  providers.Install(Feature::kMedia, std::move(media_provider));
  auto capture_provider = CaptureProvider(
      [&views](const Owner& owner, const std::string& operation,
               const std::string& payload, ProviderReply reply) {
        auto found = views.find(owner.view);
        if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
        found->second->CaptureCall(operation, payload, std::move(reply));
      });
  capture_provider.resource_call =
      [&views](const Owner& owner, const std::string& operation,
               const std::string& payload, ProviderReply reply, base::ScopedFD fd) {
        auto found = views.find(owner.view);
        if (found == views.end()) { reply(ProviderResult::kCancelled, {}); return; }
        found->second->CaptureResource(operation, payload, std::move(reply), std::move(fd));
      };
  providers.Install(Feature::kCapture, std::move(capture_provider));
  ProtectionReport report;
  report.bootstrap_before_engine = true;
  report.inherited_handles_closed = true;
  report.runtime_supervision = true;
  report.filesystem = developmental ? Protection::kUnavailable : Protection::kDataWritesDenied;
  report.ram_scratch = true;
  ControlQueue outgoing;
  auto emit = [&outgoing, &peer](Envelope envelope) {
    outgoing.Push(std::move(envelope), peer.HasPendingSend());
  };
  certificates::CertificateHost certificate_host(
      settings.network == "cut" ? CertificateLifetime::kDocument : CertificateLifetime::kSession,
      base::BindRepeating([](std::map<uint64_t, CefRefPtr<NativeView>>* views,
                             content::WebContents* contents, bool main_frame)
                              -> certificates::CertificateHost::Page {
        for (const auto& [id, view] : *views)
          if (contents && view->web_contents() == contents)
            return {id, view->AskingDocument(main_frame)};
        return {};
      }, base::Unretained(&views)),
      base::BindRepeating([](const Emit& send, std::string operation, std::string payload) {
        std::string packed;
        if (PackExtension({Feature::kCertificates, 0, std::move(operation),
                           std::move(payload)}, &packed))
          send({Message::kExtensionEvent, {}, 0, {}, std::move(packed)});
      }, Emit(emit)));
  providers.Install(Feature::kCertificates, Provider{
      [&certificate_host](const Owner&, const std::string& operation,
                          const std::string& payload, ProviderReply reply) {
        const bool ok = certificate_host.Call(operation, payload);
        reply(ok ? ProviderResult::kOk : ProviderResult::kFailed, {});
      }});
  GuardHost guard_host(context, emit);
  providers.Install(Feature::kGuard, Provider{
      [&guard_host](const Owner& owner, const std::string& operation,
               const std::string& payload, ProviderReply reply) {
        guard_host.Call(owner, operation, payload, std::move(reply));
      }});
  StatusHost status_host(context, emit);
  providers.Install(Feature::kStatus, Provider{
      [&status_host, &views](const Owner& owner, const std::string& operation,
                             const std::string& payload, ProviderReply reply) {
        if (IsSessionScopedCall(Feature::kStatus, operation)) {
          status_host.Call(operation, payload, std::move(reply));
          return;
        }
        std::string response;
        const auto view = views.find(owner.view);
        const bool ok = operation == kGetStatusProtection &&
                        view != views.end() &&
                        view->second->ReadProtection(payload, &response);
        reply(ok ? ProviderResult::kOk : ProviderResult::kFailed,
              std::move(response));
      }});
  Envelope prepared;
  prepared.message = Message::kPrepared;
  std::string active_limits;
  uint64_t features = 0;
  for (size_t index = 0; index < kFeatureNames.size(); ++index)
    if (providers.Available(static_cast<Feature>(index)))
      features |= uint64_t{1} << index;
  features &= supported_features;
  static_assert(kMaxControlPayload >= url::kMaxURLChars + 512);
  CefRefPtr<LinuxSandboxPreflight> preflight;
  bool prepared_queued = false;
  bool prepared_delivered = false;
  bool gpu_crashed_before_prepared = false;
  std::optional<GpuRecovery> gpu_recovery;
  bool gpu_picture_failed = false;
  uint64_t recovery_epoch = 0;
  bool gpu_capture_requested = false;
  GpuHost::AlloyGuestService last_gpu_service;
  auto gpu_epoch = std::make_unique<GpuEpoch>(base::BindRepeating(
      [](bool* early_crash, std::optional<GpuRecovery>* recovery,
         GpuHost::AlloyGuestService failed, base::TimeTicks time) {
        if (*recovery) (*recovery)->ProcessCrashed(Service(failed), CrashBudget(failed), time);
        else *early_crash = true;
      }, &gpu_crashed_before_prepared, &gpu_recovery));
  bool failed = false;
  bool closing = false;
  uint64_t last_extension = 0;
  auto gpu_pictures_lost = [&] { gpu_picture_failed = true; };
  auto picture_sent = [&](bool gpu) {
    if (gpu) {
      if (gpu_recovery && !gpu_picture_failed) gpu_recovery->GpuPicture();
    }
  };
  auto reported_gpu = GpuPictureMode::kGpu;
  auto update_gpu = [&] {
    if (!settings.gpu_frames || !gpu_recovery || session.state() != State::kActive)
      return;
    const auto service = GpuHost::GetAlloyGuestService();
    if (last_gpu_service.id && service.id != last_gpu_service.id)
      gpu_recovery->ServiceLost(Service(last_gpu_service));
    last_gpu_service = service;
    const auto now = base::TimeTicks::Now();
    if (std::exchange(gpu_picture_failed, false)) {
      if (service.id) gpu_recovery->PictureFailed(Service(service), CrashBudget(service), now);
      else gpu_recovery->ServiceLost({});
    }

    // Change CEF consumers off the paint/stop callback stack. The CPU path
    // stays selected until a replacement service and actual readback progress
    // have been observed (or no live stream needs a fallback frame).
    if (!gpu_recovery->wants_gpu() && gpu_capture_requested) {
      gpu_capture_requested = false;
      CHECK_NE(recovery_epoch, std::numeric_limits<uint64_t>::max());
      ++recovery_epoch;
      for (auto& [id, view] : views) {
        view->ArmCpu(recovery_epoch);
        view->SetGpuPictures(false);
      }
    }
    using Recovery = GpuRecovery::State;
    const auto mode = gpu_recovery->state() == Recovery::kGpu ? GpuPictureMode::kGpu :
        gpu_recovery->state() == Recovery::kCpuOnly ? GpuPictureMode::kCpuOnly : GpuPictureMode::kCpu;
    if (mode != reported_gpu) {
      CHECK(LinuxRecordGpuPictureMode(active_limits, mode));
      reported_gpu = mode;
      emit({Message::kGpuPictureMode, {}, 0, {}, GpuPictureModeName(mode)});
    }

    if (gpu_recovery->state() != Recovery::kCpu) return;
    const bool cpu_observed = std::ranges::all_of(views, [recovery_epoch](const auto& entry) {
      return entry.second->CpuBarrierSatisfied(recovery_epoch);
    });
    if (!gpu_recovery->BeginRetry(Service(service), now, cpu_observed)) return;
    gpu_capture_requested = true;
    for (auto& [id, view] : views) {
      if (!view->SetGpuPictures(true)) {
        gpu_picture_failed = true;
        break;
      }
    }
  };
  popups = std::make_unique<stream::Popups>([emit](Owner opener, Owner child, std::string metadata) {
    std::string body, packed;
    PackFields({std::to_string(opener.view), std::to_string(opener.document),
                 std::to_string(opener.request), std::to_string(opener.generation), std::move(metadata)}, &body);
    if (PackExtension({Feature::kStream, 0, "window-open", std::move(body)}, &packed))
      emit({Message::kExtensionViewOffer, {}, 0, child, std::move(packed)});
  });
  CreatePopup create_popup;
  auto make_view = [&](Owner owner, int width, int height, bool pending, Created created) {
    auto begin = [&session, &providers, &popups, id = owner.view](uint64_t original_request) {
      if (auto original = session.Find(id)) { providers.Cancel(*original); popups->Cancel(*original); }
      return session.Navigate(id, original_request);
    };
    auto restart = [&session, &providers, &popups, id = owner.view] {
      if (auto original = session.Find(id)) { providers.Cancel(*original); popups->Cancel(*original); }
      return session.RestartStream(id);
    };
     auto event = [emit](Owner original, std::string operation, std::string payload) {
      std::string packed;
      if (PackExtension({Feature::kStream, 0, std::move(operation), std::move(payload)}, &packed))
         emit({Message::kExtensionEvent, {}, 0, original, std::move(packed)});
     };
     auto integration_event = [emit](Owner original, std::string operation,
                                       std::string payload) {
       std::string packed;
       if (PackExtension({Feature::kIntegration, 0, std::move(operation),
                            std::move(payload)}, &packed))
         emit({Message::kExtensionEvent, {}, 0, original, std::move(packed)});
     };
    auto view = CefRefPtr<NativeView>(new NativeView(owner, width, height, emit, begin, restart,
        std::move(event), [&resources](Envelope envelope, const std::vector<int>& handles) {
          return resources.Send(std::move(envelope), handles);
        }, std::move(integration_event), clock, reference_clock, create_popup, std::move(created),
        [&popups](uint64_t id) { popups->Abort(id); }, pending, settings.gpu_adapter,
         gpu_capture_requested, gpu_pictures_lost, picture_sent,
         certificate_host.EventsOf(owner.view)));
    if (recovery_epoch && !gpu_capture_requested) view->ArmCpu(recovery_epoch);
    return view;
  };
  create_popup = [&](Owner opener, std::string url, std::string name, int disposition,
                      bool gesture, CefRect bounds) -> std::optional<PopupClient> {
    std::string metadata, body, packed;
    if (!PackFields({std::move(url), std::move(name), std::to_string(disposition), gesture ? "1" : "0",
                      std::to_string(bounds.x), std::to_string(bounds.y), std::to_string(bounds.width),
                      std::to_string(bounds.height)}, &metadata) ||
        !PackFields({std::to_string(opener.view), std::to_string(opener.document),
                     std::to_string(opener.request), std::to_string(opener.generation), metadata}, &body) ||
        !PackExtension({Feature::kStream, 0, "window-open", body}, &packed)) {
      std::string failure;
      PackExtension({Feature::kStream, 0, "unavailable", {}}, &failure);
      emit({Message::kExtensionEvent, {}, 0, opener, std::move(failure)});
      return std::nullopt;
    }
    auto owner = session.CreateNativeView();
    if (!owner) return std::nullopt;
    auto child = make_view(*owner, bounds.width, bounds.height, true,
        [&popups, &views, parent = opener.view](Owner value) {
      if (auto found = views.find(parent); found != views.end()) found->second->ForgetPopup(value.view);
      popups->Ready(value.view);
    });
    views.emplace(owner->view, child);
    certificate_host.HoldView(owner->view);
    popups->Add(opener, *owner, std::move(metadata),
        [child, &certificate_host, id = owner->view](int width, int height, double scale) {
          if (!child->AttachWindow(width, height, scale)) return false;
          certificate_host.ReleaseView(id);
          return true;
        },
        [&session, &providers, child, id = owner->view] {
          if (session.Find(id)) providers.CancelView(id);
          session.RetireView(id); child->Close(true);
        });
    return PopupClient{owner->view, child};
  };
  auto close = [&] {
    if (closing)
      return;
    closing = true;
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
    if (media_diagnostics && session.state() == State::kActive)
      content::MediaInternals::GetInstance()->SetAlloyGuestMediaObserver({});
#endif
    certificate_host.Close();
    guard_host.Clear();
    status_host.Clear();
    providers.Close();
    popups->Close();
    session.BeginClose();
    if (preflight) preflight->Cancel();
    for (auto& [id, view] : views)
      view->Close();
  };
  while (true) {
    if (outgoing.CanProduce() && !closing) update_gpu();
    outgoing.Pump(ALLOY_GUEST_CONTROL_FD, closing);
    if (preflight) preflight->Drain();
    if (!closing && *global_ready && !context) {
      CefRefPtr<ContextReady> handler = new ContextReady(context_ready);
      context = settings.mode == "memory"
          ? AlloyCreateMemoryRequestContext(handler)
          : AlloyCreateStatelessRequestContext(settings.network == "cut" ? ALLOY_NETWORK_STATE_CUT
                                                                         : ALLOY_NETWORK_STATE_KEEP, handler);
      if (!context) {
        failed = true;
        close();
      }
    }
    if (!closing && *context_ready && !preflight) {
      preflight = new LinuxSandboxPreflight;
      if (!preflight->Start(context, settings.gpu_frames ? requested_node : std::string())) {
        failed = true;
        close();
      }
    }
    if (!closing && preflight && preflight->done() && !prepared_queued) {
      settings.gpu_frames = preflight->gpu_ready() && !gpu_crashed_before_prepared;
      auto protection = LinuxProtectionFieldsFromBootstrap(abi, preflight->facts(), facts,
          settings.gpu_frames, node_usable, startup_compositor);
      if (settings.gpu_frames) features |= kGpuPicturesCapability;
      if (!protection || !PackFields({(*protection)[0], (*protection)[1], (*protection)[2],
              (*protection)[3], (*protection)[4], "1", "1", "1", std::to_string(features)},
              &prepared.payload) || !session.Prepared(report)) {
        failed = true;
        close();
      } else {
        active_limits = std::move((*protection)[4]);
        gpu_recovery.emplace(settings.gpu_frames);
        gpu_capture_requested = settings.gpu_frames;
        last_gpu_service = GpuHost::GetAlloyGuestService();
        prepared_queued = true;
        outgoing.Push(std::move(prepared));
      }
    }
     for (auto found = views.begin(); found != views.end();) {
       found->second->SweepIntegration();
      if (found->second->closed()) {
        if (auto original = session.Find(found->first)) {
          providers.CancelView(found->first); popups->Cancel(*original); session.RetireView(found->first);
        }
        popups->Abort(found->first);
        found = views.erase(found);
      } else
        ++found;
    }
    if (closing && views.empty() && (!preflight || preflight->done()) && outgoing.empty())
      break;
    pollfd event = {ALLOY_GUEST_CONTROL_FD,
                    static_cast<short>((closing || !outgoing.CanProduce() ? 0 : POLLIN) |
                                        (outgoing.empty() ? 0 : POLLOUT)), 0};
    int observed = poll(&event, 1, 1);
    if (observed < 0 && errno == EINTR)
      continue;
    if (observed < 0 || (event.revents & (POLLHUP | POLLERR | POLLNVAL))) {
      failed = true;
      close();
      continue;
    }
    if ((event.revents & POLLOUT) && !outgoing.empty()) {
      if (peer.Send(ALLOY_GUEST_CONTROL_FD, outgoing.front())) {
        if (outgoing.front().message == Message::kPrepared)
          prepared_delivered = true;
        outgoing.pop_front();
      } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        failed = true;
        close();
      }
    }
    if (!(event.revents & POLLIN) || closing)
      continue;
    Envelope request;
    if (!peer.Receive(ALLOY_GUEST_CONTROL_FD, &request)) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        continue;
      failed = true;
      close();
      continue;
    }
    if (request.message == Message::kAccept) {
      if (!prepared_delivered || !session.Accept(settings.required, settings.developmental) ||
          !session.Activate()) {
        failed = true;
        close();
      } else {
        providers.Admit();
        emit({Message::kActive, {}, 0, {}, {}});
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
        if (media_diagnostics) {
          content::MediaInternals::GetInstance()->SetAlloyGuestMediaObserver(
              base::BindRepeating([](Emit send, int render_process_id,
                                     const ::media::MediaLogRecord& record) {
                for (auto& payload : media::EncodeDiagnostics(render_process_id, record))
                  send({Message::kMediaDiagnostic, {}, 0, {}, std::move(payload)});
              }, Emit(emit)));
        }
#endif
      }
    } else if (request.message == Message::kClose) {
      close();
    } else if (session.state() != State::kActive) {
      failed = true;
      close();
    } else if (request.message == Message::kCreateView) {
      std::vector<std::string> size;
      int width = 0, height = 0;
      auto owner = session.CreateView(request.owner.request);
      if (!owner || *owner != request.owner || !UnpackFields(request.payload, 2, &size) ||
          !base::StringToInt(size[0], &width) || !base::StringToInt(size[1], &height) ||
          width <= 0 || height <= 0) {
        failed = true;
        close();
        continue;
      }
      CefRefPtr<NativeView> view = make_view(*owner, width, height, false,
          [emit](Owner value) { emit({Message::kViewCreated, {}, 0, value, {}}); });
      views.emplace(owner->view, view);
      CefWindowInfo window;
      window.SetAsWindowless(kNullWindowHandle);
      window.shared_texture_enabled = view->uses_gpu_pictures();
      window.external_begin_frame_enabled = false;
      CefBrowserSettings browser_settings;
      if (!CefBrowserHost::CreateBrowserSync(window, view, "", browser_settings, nullptr, context)) {
        session.RetireView(owner->view);
        views.erase(owner->view);
        emit({Message::kViewClosed, {}, 0, *owner, "failed"});
      }
    } else if (request.message == Message::kNavigate) {
      auto found = views.find(request.owner.view);
      std::vector<std::string> url;
      if (!IsAppNavigation(request.owner.request) || !UnpackFields(request.payload, 1, &url)) {
        failed = true;
        close();
        continue;
      }
      if (found == views.end() || !session.CanNavigate(request.owner)) {
        request.owner.document = 0;
        emit({Message::kCancel, {}, 0, request.owner, {}});
        continue;
      }
      GURL normalized = url_util::MakeGURL(url[0], /*fixup=*/false);
      if (!normalized.is_valid()) {
        // The SDK validates before admission. An invalid internal command is
        // a protocol violation, never a completion for the unchanged document.
        failed = true;
        close();
        continue;
      }
      found->second->Navigate(request.owner.request, normalized);
    } else if (request.message == Message::kNavigationControl) {
      NavigationControl control;
      if (!UnpackNavigationControl(request.payload, &control) ||
          !ValidNavigationControl(control, request.owner.request)) {
        failed = true;
        close();
        continue;
      }
      // Unlike a URL, this is not tied to the document it was issued against:
      // the second of two quick GoBack() calls must still go back.
      auto found = views.find(request.owner.view);
      if (found != views.end() && session.Find(request.owner.view)) {
        found->second->Control(request.owner.request, control);
      } else if (request.owner.request) {
        request.owner.document = 0;
        emit({Message::kCancel, {}, 0, request.owner, {}});
      }
    } else if (request.message == Message::kExtensionCall) {
      ExtensionRequest extension;
      if (!UnpackExtension(request.payload, &extension) ||
          extension.id <= last_extension) {
        failed = true;
        close();
        continue;
      }
      last_extension = extension.id;
      stream::Resource guard;
      DeliveryCheck check;
      base::ScopedFD pcm;
      if (IsCaptureResource(extension.feature, extension.operation)) {
        stream::Resource resource;
        if (!resources.Receive(&resource) ||
            !MatchesResourcePair(resource, request.owner, extension, 1)) {
          failed = true;
          close();
          continue;
        }
        pcm = std::move(resource.handles.front());
      } else if (IsViewWork(extension.feature, extension.operation)) {
        const size_t expected = extension.operation == kGuardedInputOperation ||
            extension.operation == kGuardedPublicationOperation ? 2 : 1;
        if (!resources.Receive(&guard) ||
            !MatchesResourcePair(guard, request.owner, extension, expected) ||
            !std::ranges::all_of(guard.handles, [](const auto& fd) {
              struct stat info;
              return fstat(fd.get(), &info) == 0 && S_ISFIFO(info.st_mode) &&
                  (fcntl(fd.get(), F_GETFL) & O_ACCMODE) == O_RDONLY;
            })) {
          failed = true;
          close();
          continue;
        }
        // Received with CLOEXEC. Keep the readers with the native request even
        // when final dispatch awaits the renderer or a file snapshot.
        check = [ends = std::make_shared<decltype(guard.handles)>(std::move(guard.handles))] {
          if (ends->empty()) return false;
          pollfd pipes[2] = {};
          for (size_t i = 0; i < ends->size(); ++i) pipes[i] = {(*ends)[i].get(), POLLIN, 0};
          int ready;
          do { ready = poll(pipes, ends->size(), 0); } while (ready < 0 && errno == EINTR);
          return ready == 0;  // EOF, data or descriptor error all fail closed.
        };
        if (extension.operation == kGuardedInputOperation) extension.operation = "input";
        if (extension.operation == kGuardedPublicationOperation) extension.operation = "complete-ui";
      }
      // The one generic route. Providers validates the original native owner,
      // cancellation and exactly-once completion for every extension feature.
      auto reply = [emit, clock, owner = request.owner, feature = extension.feature, id = extension.id]
          (ProviderResult result, std::string payload) {
        std::string packed;
        if (PackExtensionReply({feature, id, result, clock(), std::move(payload)}, &packed))
          emit({Message::kExtensionReply, {}, 0, owner, std::move(packed)});
      };
      if (!(features & (uint64_t{1} << static_cast<size_t>(extension.feature)))) {
        reply(ProviderResult::kUnavailable, {});
      } else {
        providers.Invoke(extension.feature, request.owner, extension.operation, extension.payload,
                           std::move(reply), std::move(check), std::move(pcm));
      }
    } else if (request.message == Message::kCloseView) {
      auto found = views.find(request.owner.view);
      if (found != views.end()) {
        if (auto original = session.Find(request.owner.view)) popups->Cancel(*original);
        session.RetireView(request.owner.view);
        found->second->Close();
      }
    } else {
      failed = true;
      close();
    }
  }
  views.clear();
  gpu_epoch.reset();
  preflight = nullptr;
  context = nullptr;
  CefShutdown();
  // The app's final acknowledgement also waits for supervisor-owned children.
  if (!failed) {
    while (!peer.Send(ALLOY_GUEST_CONTROL_FD, {Message::kClosed, {}, 0, {}, {}})) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        failed = true;
        break;
      }
      pollfd writable = {ALLOY_GUEST_CONTROL_FD, POLLOUT, 0};
      if (poll(&writable, 1, -1) < 0 && errno != EINTR) {
        failed = true;
        break;
      }
    }
  }
  return failed ? 125 : 0;
}
}  // namespace
}  // namespace alloy::guest

int AlloyRunGuestHost(const CefMainArgs& args) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!alloy_guest_is_runtime())
    return 125;
  // No app-side initialization or sandbox changes occur through this entry.
  int child = CefExecuteProcess(args, nullptr, nullptr);
  if (child >= 0)
    return child;
  return alloy::guest::RunBrowser(args);
}
