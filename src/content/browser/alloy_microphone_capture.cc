// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/alloy_microphone_capture.h"

#include <memory>
#include <utility>

#include "base/check.h"
#include "base/supports_user_data.h"
#include "brave/alloy/guest/capture/browser_microphone_transport.h"
#include "content/public/browser/alloy_document_state.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "url/origin.h"

namespace content {
using Broker = alloy::capture::MicrophoneBroker;

class AlloyMicrophoneDocument final : public base::SupportsUserData::Data {
 public:
  explicit AlloyMicrophoneDocument(scoped_refptr<Broker> broker)
      : broker_(std::move(broker)), id_(broker_->OpenDocument()) {}
  ~AlloyMicrophoneDocument() override {
    weak_factory_.InvalidateWeakPtrs();
    broker_->RetireDocument(id_);
  }

  scoped_refptr<Broker> broker() const { return broker_; }
  Broker::Document id() const { return id_; }
  base::WeakPtr<AlloyMicrophoneDocument> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }

 private:
  const scoped_refptr<Broker> broker_;
  const Broker::Document id_;
  base::WeakPtrFactory<AlloyMicrophoneDocument> weak_factory_{this};
};

namespace {
const int kMicrophoneDocumentKey = 0;

uint64_t NextMicrophoneViewId() {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  static uint64_t next_id = 0;
  CHECK(++next_id);
  return next_id;
}

class MicrophoneView final : public WebContentsObserver,
                             public WebContentsUserData<MicrophoneView> {
 public:
  ~MicrophoneView() override { broker_->Close(); }

  const scoped_refptr<Broker>& broker() const { return broker_; }

  void RenderFrameDeleted(RenderFrameHost* frame) override {
    // A renderer can die without destroying its RFH. Retire the canonical
    // capture document here as well as via normal document user-data teardown.
    if (auto owner = AlloyDocumentStateOwner(frame)) {
      owner->RemoveUserData(&kMicrophoneDocumentKey);
    }
  }

  void WebContentsDestroyed() override { broker_->Close(); }

 private:
  friend class WebContentsUserData<MicrophoneView>;

  explicit MicrophoneView(WebContents* view)
      : MicrophoneView(view, NextMicrophoneViewId(), nullptr) {}

  MicrophoneView(WebContents* view,
                 uint64_t view_id,
                 std::shared_ptr<alloy::guest::ViewReferee> referee)
      : WebContentsObserver(view),
        WebContentsUserData<MicrophoneView>(*view),
        broker_(base::MakeRefCounted<Broker>(
            view_id, referee ? std::move(referee)
                             : std::make_shared<alloy::guest::ViewReferee>(view_id),
            alloy::capture::CreateBrowserMicrophoneTransport())) {}

  const scoped_refptr<Broker> broker_;
  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

WEB_CONTENTS_USER_DATA_KEY_IMPL(MicrophoneView);

base::WeakPtr<AlloyMicrophoneDocument> AdmitMicrophoneDocument(
    RenderFrameHost& frame) {
  auto owner = AlloyDocumentStateOwner(&frame);
  auto* view = WebContents::FromRenderFrameHost(&frame);
  if (!owner || !view || !frame.IsRenderFrameLive()) {
    return {};
  }
  if (auto* document = static_cast<AlloyMicrophoneDocument*>(
          owner->GetUserData(&kMicrophoneDocumentKey))) {
    return document->GetWeakPtr();
  }
  auto broker = GetOrCreateAlloyMicrophoneBroker(*view);
  if (!broker) {
    return {};
  }
  auto entry = std::make_unique<AlloyMicrophoneDocument>(std::move(broker));
  auto weak = entry->GetWeakPtr();
  owner->SetUserData(&kMicrophoneDocumentKey, std::move(entry));
  return weak;
}

}  // namespace

scoped_refptr<Broker> GetOrCreateAlloyMicrophoneBroker(WebContents& view) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (view.IsBeingDestroyed()) {
    return nullptr;
  }
  return MicrophoneView::GetOrCreateForWebContents(&view)->broker();
}

scoped_refptr<Broker> InstallAlloyGuestMicrophoneBroker(
    WebContents& view,
    uint64_t view_id,
    std::shared_ptr<alloy::guest::ViewReferee> referee) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  CHECK(!MicrophoneView::FromWebContents(&view));
  MicrophoneView::CreateForWebContents(&view, view_id, std::move(referee));
  return MicrophoneView::FromWebContents(&view)->broker();
}

AlloyMicrophoneAdmission::AlloyMicrophoneAdmission(RenderFrameHost& frame)
    : document_(frame.GetWeakDocumentPtr()),
      admission_(AdmitMicrophoneDocument(frame)) {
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

void AlloyMicrophoneAdmission::Request(const std::string& id,
                                       Ready ready) const {
  auto* frame = GetLiveFrame();
  if (!frame) {
    std::move(ready).Run(Broker::Result::kRetired, {}, {});
    return;
  }
  auto broker = admission_->broker();
  broker->Request(admission_->id(), frame->GetLastCommittedOrigin().Serialize(),
                  id,
                  base::BindOnce(
                      [](scoped_refptr<Broker> broker, Ready ready,
                         Broker::Result result, Broker::Endpoint endpoint) {
                        base::ScopedClosureRunner release;
                        if (result == Broker::Result::kAllowed) {
                          release.ReplaceClosure(base::BindOnce(
                              &Broker::Stop, std::move(broker), endpoint));
                        }
                        std::move(ready).Run(result, endpoint,
                                             std::move(release));
                      },
                      broker, std::move(ready)));
}

}  // namespace content
