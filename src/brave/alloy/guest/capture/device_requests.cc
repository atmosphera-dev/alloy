// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/device_requests.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/task/bind_post_task.h"
#include "brave/alloy/guest/capture/microphone_broker.h"

namespace alloy::capture {

std::vector<std::string> MicrophoneCandidates(
    base::span<const std::string> catalog,
    base::span<const std::string> eligible) {
  if (eligible.empty()) {
    return {catalog.begin(), catalog.end()};
  }
  std::vector<std::string> candidates;
  for (const auto& id : eligible) {
    if (std::ranges::contains(catalog, id)) {
      candidates.push_back(id);
    }
  }
  return candidates;
}

RequestedDevices ScopeRequestedDevices(
    RequestedDevices requested,
    bool microphone,
    bool camera,
    base::FunctionRef<std::string(const std::string&)> microphone_id) {
  RequestedDevices scoped;
  if (microphone) {
    for (const auto& id : requested.microphones) {
      if (auto app_id = microphone_id(id); !app_id.empty()) {
        scoped.microphones.push_back(std::move(app_id));
      }
    }
    scoped.microphone_exact = requested.microphone_exact;
  }
  if (camera) {
    scoped.cameras = std::move(requested.cameras);
    scoped.camera_exact = requested.camera_exact;
  }
  return scoped;
}

CaptureStartFailure RequestFailure(CaptureRequestOutcome outcome) {
  return outcome == CaptureRequestOutcome::kFailed
             ? CaptureStartFailure::kNotFound
             : CaptureStartFailure::kNotAllowed;
}

DeviceRequests::DeviceRequests(std::shared_ptr<CaptureViewOwner> owner)
    : runner_(base::SequencedTaskRunner::GetCurrentDefault()),
      owner_(std::move(owner)) {
  CHECK(owner_);
}

DeviceRequests::~DeviceRequests() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
}

void DeviceRequests::SetMicrophone(base::WeakPtr<MicrophoneBroker> broker) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  microphone_ = broker;
  microphone_unbind_ =
      broker ? broker->ObserveUnbind(base::BindRepeating(
                   &DeviceRequests::CancelKind, weak_factory_.GetWeakPtr(),
                   DeviceKind::kMicrophone))
             : base::CallbackListSubscription();
}

void DeviceRequests::SetCamera(base::WeakPtr<CameraBroker> broker) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  camera_ = broker;
  camera_unbind_ =
      broker ? broker->ObserveUnbind(base::BindRepeating(
                   &DeviceRequests::CancelKind, weak_factory_.GetWeakPtr(),
                   DeviceKind::kCamera))
             : base::CallbackListSubscription();
}

DeviceRequests::Releases DeviceRequests::Request(Document document,
                                                 DeviceRequestInfo info,
                                                 Candidates candidates,
                                                 Ready ready) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const bool wants_microphone = !candidates.microphones.empty();
  const bool wants_camera = !candidates.cameras.empty();
  // Decision (h): every requested kind needs its bound provider.
  const auto microphone_provider =
      wants_microphone && microphone_ ? microphone_->request_provider() : nullptr;
  const auto camera_provider =
      wants_camera && camera_ ? camera_->request_provider() : nullptr;
  if ((!wants_microphone && !wants_camera) ||
      (wants_microphone && !microphone_provider) ||
      (wants_camera && !camera_provider) || !owner_->IsLive(document)) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotAllowed));
    return {};
  }
  std::erase_if(candidates.microphones, [this](const std::string& id) {
    return microphone_->ProviderId(id).empty();
  });
  if (wants_microphone && candidates.microphones.empty()) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotFound));
    return {};
  }

  const auto key = Endpoint::Create();
  Record record;
  record.microphone.requested = wants_microphone;
  record.camera.requested = wants_camera;
  // Grant reuse (decision 21) per kind: a granted device isn't asked again.
  for (const auto& id : candidates.microphones) {
    if (microphone_->HasConsent(document, id)) {
      record.microphone.id = id;
      break;
    }
  }
  for (const auto& camera : candidates.cameras) {
    if (camera_->HasGrant(document, camera.device)) {
      record.camera.id = camera.device;
      break;
    }
  }
  Releases releases;
  if (wants_microphone) {
    releases.microphone = CaptureRelease(
        base::BindOnce(&DeviceRequests::PageStop, weak_factory_.GetWeakPtr(),
                       key, DeviceKind::kMicrophone));
    ++record.releases;
  }
  if (wants_camera) {
    releases.camera = CaptureRelease(
        base::BindOnce(&DeviceRequests::PageStop, weak_factory_.GetWeakPtr(),
                       key, DeviceKind::kCamera));
    ++record.releases;
  }
  record.candidates = std::move(candidates);
  record.ready = std::move(ready);
  const bool ask_microphone = wants_microphone && record.microphone.id.empty();
  const bool ask_camera = wants_camera && record.camera.id.empty();
  if (!ask_microphone && !ask_camera) {
    records_.emplace(key, std::move(record));
    Start(key, document, 0);
    return releases;
  }

  auto admission = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), key](auto) {
        if (weak) {
          weak->OnRequestEnded(key);
        }
      });
  if (!admission) {
    std::move(record.ready)
        .Run(base::unexpected(CaptureStartFailure::kNotAllowed));
    return {};
  }
  info.owner = admission->owner;
  info.microphones.clear();
  info.cameras.clear();
  if (ask_microphone) {
    for (const auto& id : record.candidates.microphones) {
      info.microphones.push_back(microphone_->ProviderId(id));
    }
  }
  if (ask_camera) {
    for (const auto& camera : record.candidates.cameras) {
      info.cameras.push_back(camera.device);
    }
  }
  info.requested = ScopeRequestedDevices(
      std::move(info.requested), ask_microphone, ask_camera,
      [this](const std::string& id) { return microphone_->ProviderId(id); });
  info.catalog_generation = owner_->catalog_generation();
  auto consent = std::make_shared<DeviceConsent>(
      info.microphones, info.cameras,
      base::BindPostTask(runner_,
                         base::BindOnce(&DeviceRequests::OnConsent,
                                        weak_factory_.GetWeakPtr(), key)));
  record.owner = info.owner;
  record.ticket = admission->ticket;
  record.consent = consent;
  record.provider = ask_microphone ? microphone_provider : camera_provider;
  auto provider = record.provider;
  records_.emplace(key, std::move(record));
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<DeviceRequestProvider> provider,
                           DeviceRequestInfo info,
                           std::shared_ptr<DeviceConsent> consent) {
                          provider->OnCaptureRequest(info, std::move(consent));
                        },
                        std::move(provider), std::move(info), std::move(consent)));
  return releases;
}

void DeviceRequests::RemoveCamera(const std::string& device) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  for (auto& [key, record] : records_) {
    if (AskPending(record)) {
      std::erase_if(record.candidates.cameras,
                    [&device](const CameraStreamInfo& camera) {
                      return camera.device == device;
                    });
      if (record.camera.id == device) {
        record.camera.id.clear();
      }
    }
  }
}

DeviceRequests::Record* DeviceRequests::Find(Endpoint key) {
  const auto found = records_.find(key);
  return found == records_.end() ? nullptr : &found->second;
}

bool DeviceRequests::AskPending(const Record& record) const {
  return record.ticket && owner_->referee().Pending(*record.ticket);
}

void DeviceRequests::OnConsent(Endpoint key,
                               std::optional<DeviceSelection> selection) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* record = Find(key);
  if (!record || !AskPending(*record)) {
    return;
  }
  const auto document = record->owner.document;
  std::string microphone;
  if (selection && record->microphone.requested) {
    if (!record->microphone.id.empty()) {
      // Reused grant omitted from the prompt: it must still be live on the
      // broker and in the catalog; never restore a revoked grant.
      if (microphone_ &&
          microphone_->HasConsent(document, record->microphone.id) &&
          !microphone_->ProviderId(record->microphone.id).empty()) {
        microphone = record->microphone.id;
      }
    } else if (!selection->microphone.empty()) {
      microphone = microphone_ ? microphone_->CatalogId(selection->microphone)
                               : std::string();
      if (!std::ranges::contains(record->candidates.microphones, microphone)) {
        microphone.clear();
      }
    }
  }
  std::string camera;
  if (selection && record->camera.requested) {
    if (!record->camera.id.empty()) {
      // Reused grant omitted from the prompt: it must still be live on the
      // broker and present in candidates.
      if (camera_ && camera_->HasGrant(document, record->camera.id) &&
          std::ranges::contains(record->candidates.cameras, record->camera.id,
                                &CameraStreamInfo::device)) {
        camera = record->camera.id;
      }
    } else if (!selection->camera.empty() &&
               std::ranges::contains(record->candidates.cameras,
                                     selection->camera,
                                     &CameraStreamInfo::device)) {
      camera = selection->camera;
    }
  }
  // Both or deny (v3 section 3, row 3); validate both before committing either
  // grant so a missing or revoked device cannot leak the other kind's grant.
  const bool complete =
      (!record->microphone.requested ||
       (!microphone.empty() && microphone_ && microphone_->request_provider() &&
        !microphone_->ProviderId(microphone).empty())) &&
      (!record->camera.requested ||
       (!camera.empty() && camera_ && camera_->request_provider()));
  if (!selection || !complete || !owner_->IsLive(document)) {
    record->outcome = selection ? CaptureRequestOutcome::kFailed
                                : CaptureRequestOutcome::kDenied;
    owner_->referee().Resolve(*record->ticket,
                              guest::ViewReferee::Outcome::kFailed);
    return;
  }
  if (record->microphone.requested) {
    CHECK(microphone_->Grant(document, microphone));
  }
  if (record->camera.requested) {
    CHECK(camera_->Grant(document, camera));
  }
  record->microphone.id = microphone;
  record->camera.id = camera;
  record->outcome = CaptureRequestOutcome::kAdmitted;
  const auto request_id = record->owner.request;
  owner_->referee().Resolve(*record->ticket,
                            guest::ViewReferee::Outcome::kDelivered);
  Start(key, document, request_id);
}

void DeviceRequests::OnRequestEnded(Endpoint key) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* record = Find(key);
  if (!record) {
    return;
  }
  if (auto consent = record->consent.lock()) {
    consent->Cancel();
  }
  runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](std::shared_ptr<DeviceRequestProvider> provider, uint64_t id,
             CaptureRequestOutcome outcome, CaptureEndReason cancel_reason) {
            provider->OnCaptureRequestEnded(id, outcome, cancel_reason);
          },
          std::move(record->provider), record->owner.request, record->outcome,
          record->cancel_reason));
  if (record->outcome != CaptureRequestOutcome::kAdmitted) {
    record->failed = true;
    runner_->PostTask(FROM_HERE,
                      base::BindOnce(std::move(record->ready),
                                     base::unexpected(
                                         RequestFailure(record->outcome))));
  }
  MaybeForget(key);
}

void DeviceRequests::Start(Endpoint key, Document document, uint64_t request_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto observer = [this, key](DeviceKind kind) {
    return CaptureStreamObserver{
        base::BindOnce(&DeviceRequests::OnLive, weak_factory_.GetWeakPtr(), key,
                       kind),
        base::BindOnce(&DeviceRequests::OnEnded, weak_factory_.GetWeakPtr(),
                       key, kind)};
  };
  auto* record = Find(key);
  if (!record) {
    return;  // The page released everything as the request ended.
  }
  if (record->microphone.requested) {
    record->microphone.endpoint =
        microphone_ ? microphone_->StartRequested(document, record->microphone.id,
                                                  request_id,
                                                  observer(DeviceKind::kMicrophone))
                    : Endpoint();
  }
  if (record->camera.requested) {
    const auto camera = std::ranges::find(record->candidates.cameras,
                                          record->camera.id,
                                          &CameraStreamInfo::device);
    CHECK(camera != record->candidates.cameras.end());
    auto info = *camera;
    info.request_id = request_id;
    record->camera.endpoint =
        camera_ ? camera_->StartRequested(document, std::move(info),
                                          observer(DeviceKind::kCamera))
                : Endpoint();
  }
  // A refused start has no stream to end; the others end as it would have.
  if ((record->microphone.requested && record->microphone.endpoint.is_empty()) ||
      (record->camera.requested && record->camera.endpoint.is_empty())) {
    record->microphone.ended |= record->microphone.endpoint.is_empty();
    record->camera.ended |= record->camera.endpoint.is_empty();
    Fail(*record, CaptureEndReason::kStartFailed,
         CaptureStartFailure::kNotAllowed);
  }
}

void DeviceRequests::OnLive(Endpoint key, DeviceKind kind, Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* record = Find(key);
  if (!record || record->failed) {
    return;
  }
  (kind == DeviceKind::kMicrophone ? record->microphone : record->camera).live =
      true;
  const auto ready = [](const Member& member) {
    return !member.requested || member.live;
  };
  if (record->published || !ready(record->microphone) || !ready(record->camera)) {
    return;
  }
  record->published = true;
  std::move(record->ready)
      .Run(Granted{record->microphone.endpoint, record->microphone.id,
                   record->camera.endpoint, record->camera.id});
  MaybeForget(key);
}

void DeviceRequests::OnEnded(Endpoint key,
                             DeviceKind kind,
                             CaptureEndReason reason,
                             CaptureStartFailure failure) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* record = Find(key);
  if (!record) {
    return;
  }
  (kind == DeviceKind::kMicrophone ? record->microphone : record->camera).ended =
      true;
  if (!record->published && !record->failed) {
    Fail(*record, reason, failure);
  }
  MaybeForget(key);
}

void DeviceRequests::Fail(Record& record,
                          CaptureEndReason reason,
                          CaptureStartFailure failure) {
  record.failed = true;
  if (!record.microphone.ended && !record.microphone.endpoint.is_empty()) {
    EndMember(DeviceKind::kMicrophone, record.microphone, reason, failure);
  }
  if (!record.camera.ended && !record.camera.endpoint.is_empty()) {
    EndMember(DeviceKind::kCamera, record.camera, reason, failure);
  }
  runner_->PostTask(FROM_HERE, base::BindOnce(std::move(record.ready),
                                              base::unexpected(failure)));
}

void DeviceRequests::EndMember(DeviceKind kind,
                               const Member& member,
                               CaptureEndReason reason,
                               CaptureStartFailure failure) {
  if (kind == DeviceKind::kMicrophone) {
    if (microphone_) {
      microphone_->End(member.endpoint, reason, failure);
    }
  } else if (camera_) {
    camera_->End(member.endpoint, reason, failure);
  }
}

void DeviceRequests::PageStop(Endpoint key,
                              DeviceKind kind,
                              CaptureStopReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* record = Find(key);
  if (!record) {
    return;
  }
  --record->releases;
  if (AskPending(*record)) {
    record->cancel_reason = RequestCancelForPageStop(reason);
    owner_->referee().Resolve(*record->ticket,
                              guest::ViewReferee::Outcome::kCancelled);
  } else if (const auto& member = kind == DeviceKind::kMicrophone
                                      ? record->microphone
                                      : record->camera;
             !member.endpoint.is_empty() && !member.ended) {
    const auto endpoint = member.endpoint;
    if (kind == DeviceKind::kMicrophone) {
      if (microphone_) {
        microphone_->PageStop(endpoint, reason);
      }
    } else if (camera_) {
      camera_->PageStop(endpoint, reason);
    }
  }
  MaybeForget(key);
}

void DeviceRequests::CancelKind(DeviceKind kind, CaptureEndReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  std::vector<guest::ViewReferee::Ticket> tickets;
  for (auto& [key, record] : records_) {
    const auto& member =
        kind == DeviceKind::kMicrophone ? record.microphone : record.camera;
    if (member.requested && AskPending(record)) {
      record.cancel_reason = reason;
      tickets.push_back(*record.ticket);
    }
  }
  owner_->referee().RetireTickets(tickets);
}

void DeviceRequests::MaybeForget(Endpoint key) {
  auto* record = Find(key);
  if (!record || record->releases > 0 || AskPending(*record)) {
    return;
  }
  const auto settled = [](const Member& member) {
    return !member.requested || member.ended || member.endpoint.is_empty();
  };
  if (record->published || record->failed ||
      (settled(record->microphone) && settled(record->camera))) {
    records_.erase(key);
  }
}

}  // namespace alloy::capture
