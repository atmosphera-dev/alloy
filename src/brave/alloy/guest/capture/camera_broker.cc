// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/camera_broker.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/notreached.h"
#include "base/task/bind_post_task.h"
#include "base/task/sequenced_task_runner.h"

namespace alloy::capture {
namespace {

CameraBroker::Ready BindDevice(CameraBroker::RequestReady ready,
                               std::string id) {
  return base::BindOnce(
      [](CameraBroker::RequestReady ready, std::string id,
         base::expected<CameraBroker::Endpoint, CameraStartFailure> result) {
        std::move(ready).Run(std::move(result), std::move(id));
      },
      std::move(ready), std::move(id));
}

}  // namespace

CameraEndReason CameraEndForPageStop(CaptureStopReason reason, bool live) {
  switch (ResolvePageStopReason(reason)) {
    case CaptureStopReason::kTrackStopped:
      return live ? CameraEndReason::kTrackStopped
                  : CameraEndReason::kPageAborted;
    case CaptureStopReason::kDeviceError:
      return CameraEndReason::kDeviceError;
    case CaptureStopReason::kViewClosed:
      return CameraEndReason::kViewClosed;
    case CaptureStopReason::kUnspecified:
    case CaptureStopReason::kDocumentEnded:
      return CameraEndReason::kDocumentEnded;
  }
  NOTREACHED();
}

CameraEndReason CameraRequestCancelForPageStop(CaptureStopReason reason) {
  switch (ResolvePageStopReason(reason)) {
    case CaptureStopReason::kUnspecified:
    case CaptureStopReason::kDocumentEnded:
      return CameraEndReason::kDocumentEnded;
    case CaptureStopReason::kViewClosed:
      return CameraEndReason::kViewClosed;
    case CaptureStopReason::kTrackStopped:
    case CaptureStopReason::kDeviceError:
      return CameraEndReason::kPageAborted;
  }
  NOTREACHED();
}

CameraConsent::CameraConsent(std::vector<std::string> candidates, Answer answer)
    : candidates_(std::move(candidates)), answer_(std::move(answer)) {}

CameraConsent::~CameraConsent() { Deny(); }

bool CameraConsent::Allow(const std::string& id) {
  if (!answer_ || !std::ranges::contains(candidates_, id)) {
    return false;
  }
  std::move(answer_).Run(id);
  return true;
}

void CameraConsent::Deny() {
  if (answer_) {
    std::move(answer_).Run(std::nullopt);
  }
}

void CameraConsent::Cancel() { answer_.Reset(); }

CameraBroker::CameraBroker(std::shared_ptr<CameraProvider> provider,
                           std::unique_ptr<CameraTransport> transport,
                            std::shared_ptr<CaptureViewOwner> owner)
    : runner_(base::SequencedTaskRunner::GetCurrentDefault()),
      provider_(std::move(provider)),
      transport_(std::move(transport)),
      owner_(std::move(owner)) {
  CHECK(provider_ && transport_ && owner_);
  document_retirement_ = owner_->ObserveDocumentRetirement(base::BindRepeating(
      &CameraBroker::ForgetDocument, base::Unretained(this)));
  view_closed_ = owner_->ObserveViewClosed(
      base::BindRepeating(&CameraBroker::Unbind, base::Unretained(this),
                          CameraEndReason::kViewClosed));
}

CameraBroker::~CameraBroker() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  CHECK(requests_.empty());
  CHECK(streams_.empty());
}

bool CameraBroker::Grant(CaptureViewOwner::Document document,
                         const std::string& device) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || !owner_->IsLive(document) || device.empty()) {
    return false;
  }
  grants_[document].insert(device);
  return true;
}

bool CameraBroker::HasGrant(CaptureViewOwner::Document document,
                            const std::string& device) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto it = grants_.find(document);
  return owner_->IsLive(document) && it != grants_.end() &&
         it->second.contains(device);
}

void CameraBroker::RevokeGrants(CaptureViewOwner::Document document) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  ForgetDocument(document);
  RetireMatchingStreams(
      [document](const CameraStreamInfo& info) {
        return info.owner.document == document;
      },
      CameraEndReason::kRevoked);
}

void CameraBroker::RemoveDevice(const std::string& device) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  for (auto& [endpoint, request] : requests_) {
    std::erase_if(request.candidates, [&](const auto& candidate) {
      return candidate.device == device;
    });
  }
  for (auto& entry : grants_) {
    entry.second.erase(device);
  }
  std::erase_if(grants_, [](const auto& entry) { return entry.second.empty(); });
  RetireMatchingStreams(
      [&device](const CameraStreamInfo& info) { return info.device == device; },
      CameraEndReason::kDeviceRemoved);
}

void CameraBroker::ForgetDocument(CaptureViewOwner::Document document) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  grants_.erase(document);
}

void CameraBroker::RetireMatchingStreams(
    base::FunctionRef<bool(const CameraStreamInfo&)> matches,
    CameraEndReason reason) {
  std::vector<guest::ViewReferee::Ticket> tickets;
  for (auto& [endpoint, stream] : streams_) {
    if (matches(stream.info) && owner_->referee().Pending(stream.ticket)) {
      stream.end_reason = reason;
      tickets.push_back(stream.ticket);
    }
  }
  owner_->referee().RetireTickets(tickets);
}

CaptureRelease CameraBroker::Request(
    CaptureViewOwner::Document document,
    CameraRequestInfo info,
    std::vector<CameraStreamInfo> candidates,
    RequestReady ready) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || candidates.empty() || !owner_->IsLive(document)) {
    std::move(ready).Run(base::unexpected(CameraStartFailure::kNotAllowed), {});
    return {};
  }
  const auto endpoint = Endpoint::Create();
  auto release = CaptureRelease(base::BindOnce(
      &CameraBroker::PageStop, weak_factory_.GetWeakPtr(), endpoint));
  auto granted = std::ranges::find_if(candidates, [&](const auto& candidate) {
    return HasGrant(document, candidate.device);
  });
  if (granted != candidates.end()) {
    auto id = granted->device;
    StartEndpoint(endpoint, document, std::move(*granted),
                  BindDevice(std::move(ready), std::move(id)));
    return release;
  }

  auto admission = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->OnRequestEnded(endpoint);
        }
      });
  if (!admission) {
    std::move(ready).Run(base::unexpected(CameraStartFailure::kNotAllowed), {});
    return {};
  }
  info.owner = admission->owner;
  auto consent = std::make_shared<CameraConsent>(
      info.candidates, base::BindPostTask(
                           runner_, base::BindOnce(&CameraBroker::OnConsent,
                                                   weak_factory_.GetWeakPtr(),
                                                   endpoint)));
  requests_.emplace(endpoint, RequestState{info.owner, admission->ticket, consent,
                                           std::move(candidates), std::move(ready)});
  runner_->PostTask(
      FROM_HERE, base::BindOnce(
                     [](std::shared_ptr<CameraProvider> provider,
                        CameraRequestInfo info,
                        std::shared_ptr<CameraConsent> consent) {
                       provider->OnCaptureRequest(info, std::move(consent));
                     },
                     provider_, std::move(info), std::move(consent)));
  return release;
}

void CameraBroker::OnConsent(Endpoint endpoint, std::optional<std::string> id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto it = requests_.find(endpoint);
  if (it == requests_.end() || !owner_->referee().Pending(it->second.ticket)) {
    return;
  }
  auto& request = it->second;
  auto candidate = id ? std::ranges::find(request.candidates, *id,
                                          &CameraStreamInfo::device)
                      : request.candidates.end();
  if (candidate == request.candidates.end() ||
      !Grant(request.owner.document, candidate->device)) {
    request.outcome = id ? CameraRequestOutcome::kFailed
                         : CameraRequestOutcome::kDenied;
    owner_->referee().Resolve(request.ticket,
                              guest::ViewReferee::Outcome::kFailed);
    return;
  }
  auto info = std::move(*candidate);
  auto ready = std::move(request.ready);
  auto document = request.owner.document;
  info.request_id = request.owner.request;
  request.outcome = CameraRequestOutcome::kAdmitted;
  owner_->referee().Resolve(request.ticket,
                            guest::ViewReferee::Outcome::kDelivered);
  StartEndpoint(endpoint, document, std::move(info),
                BindDevice(std::move(ready), std::move(*id)));
}

void CameraBroker::OnRequestEnded(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto retired = requests_.extract(endpoint);
  auto& request = retired.mapped();
  if (auto consent = request.consent.lock()) {
    consent->Cancel();
  }
  runner_->PostTask(FROM_HERE, base::BindOnce(
      [](std::shared_ptr<CameraProvider> provider, uint64_t id,
         CameraRequestOutcome outcome, CameraEndReason cancel_reason) {
        provider->OnCaptureRequestEnded(id, outcome, cancel_reason);
      }, provider_, request.owner.request, request.outcome, request.cancel_reason));
  if (request.ready) {
    const auto failure = request.outcome == CameraRequestOutcome::kFailed
                             ? CameraStartFailure::kNotFound
                             : CameraStartFailure::kNotAllowed;
    runner_->PostTask(FROM_HERE, base::BindOnce(std::move(request.ready),
                                              base::unexpected(failure),
                                              std::string()));
  }
}

CameraBroker::Endpoint CameraBroker::Start(CaptureViewOwner::Document document,
                                          CameraStreamInfo info, Ready ready) {
  const auto endpoint = Endpoint::Create();
  if (!provider_ || !owner_->IsLive(document)) {
    std::move(ready).Run(base::unexpected(CameraStartFailure::kNotAllowed));
    return {};
  }
  StartEndpoint(endpoint, document, std::move(info), std::move(ready));
  return endpoint;
}

void CameraBroker::StartEndpoint(Endpoint endpoint,
                                 CaptureViewOwner::Document document,
                                 CameraStreamInfo info, Ready ready) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_) {
    std::move(ready).Run(base::unexpected(CameraStartFailure::kNotAllowed));
    return;
  }
  const auto admission = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->OnTicketEnded(endpoint);
        }
      });
  if (!admission) {
    std::move(ready).Run(base::unexpected(CameraStartFailure::kNotAllowed));
    return;
  }
  info.owner = admission->owner;
  auto reply = base::MakeRefCounted<CameraStreamStart>(
      info.requested_format, runner_,
      base::BindOnce(&CameraBroker::OnStartAnswer, weak_factory_.GetWeakPtr(),
                     endpoint));
  streams_.emplace(endpoint,
                   Stream{info, reply, std::move(ready), admission->ticket});
  // Keep start before end even if the adapter retires this stream before
  // either callback runs. Its answer will already be cancelled in that case.
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<CameraProvider> provider,
                           CameraStreamInfo info,
                           scoped_refptr<CameraStreamStart> reply) {
                          provider->OnStreamStart(info, std::move(reply));
                        },
                        provider_, std::move(info), std::move(reply)));
}

void CameraBroker::PageStop(Endpoint endpoint, CaptureStopReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto request = requests_.find(endpoint);
  if (request != requests_.end() && owner_->referee().Pending(request->second.ticket)) {
    request->second.cancel_reason = CameraRequestCancelForPageStop(reason);
    owner_->referee().Resolve(request->second.ticket,
                              guest::ViewReferee::Outcome::kCancelled);
    return;
  }
  const auto it = streams_.find(endpoint);
  if (it != streams_.end()) {
    End(endpoint,
        CameraEndForPageStop(reason, it->second.stage == Stage::kLive));
  }
}

void CameraBroker::Retire(Endpoint endpoint, CameraEndReason reason) {
  End(endpoint, reason);
}

void CameraBroker::Unbind(CameraEndReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_) {
    return;
  }
  grants_.clear();
  std::vector<guest::ViewReferee::Ticket> tickets;
  for (auto& [endpoint, request] : requests_) {
    if (owner_->referee().Pending(request.ticket)) {
      request.cancel_reason = reason;
      tickets.push_back(request.ticket);
    }
  }
  owner_->referee().RetireTickets(tickets);
  RetireMatchingStreams([](const CameraStreamInfo&) { return true; }, reason);
  runner_->PostTask(FROM_HERE, base::BindOnce(
                                  [](std::shared_ptr<CameraProvider> provider) {
                                    provider->OnUnbound();
                                  },
                                  std::move(provider_)));
}

void CameraBroker::DeviceError(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = streams_.find(endpoint);
  if (it != streams_.end() && it->second.stage == Stage::kLive) {
    End(endpoint, CameraEndReason::kDeviceError);
  }
}

void CameraBroker::OnStartAnswer(Endpoint endpoint,
                                 CameraStreamStart::Result result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = streams_.find(endpoint);
  if (it == streams_.end() || it->second.stage != Stage::kPending) {
    return;
  }
  if (!result.has_value()) {
    End(endpoint, CameraEndReason::kStartFailed, result.error());
    return;
  }
  auto& stream = it->second;
  stream.stage = Stage::kRegistering;
  transport_->Register(endpoint, stream.info, result.value(),
                       base::BindOnce(&CameraBroker::OnRegistered,
                                      weak_factory_.GetWeakPtr(), endpoint));
}

void CameraBroker::OnRegistered(Endpoint endpoint, bool registered) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = streams_.find(endpoint);
  if (it == streams_.end() || it->second.stage != Stage::kRegistering) {
    return;
  }
  if (!registered) {
    End(endpoint, CameraEndReason::kStartFailed);
    return;
  }
  auto& stream = it->second;
  stream.stage = Stage::kLive;
  std::move(stream.ready).Run(endpoint);
}

void CameraBroker::End(Endpoint endpoint,
                       CameraEndReason reason,
                       CameraStartFailure failure) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto it = streams_.find(endpoint);
  if (it == streams_.end() || !owner_->referee().Pending(it->second.ticket)) {
    return;
  }
  auto& stream = it->second;
  stream.end_reason = reason;
  stream.failure = failure;
  owner_->referee().Resolve(stream.ticket,
                            guest::ViewReferee::Outcome::kCancelled);
}

void CameraBroker::OnTicketEnded(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto retired = streams_.extract(endpoint);
  if (retired.empty()) {
    return;
  }
  auto& stream = retired.mapped();
  stream.reply->Cancel();
  if (stream.ready) {
    runner_->PostTask(FROM_HERE,
                      base::BindOnce(std::move(stream.ready),
                                     base::unexpected(stream.failure)));
  }
  runner_->PostTask(
      FROM_HERE, base::BindOnce(
                     [](std::shared_ptr<CameraProvider> provider, uint64_t id,
                        CameraEndReason reason) {
                       provider->OnStreamEnded(id, reason);
                     },
                     provider_, stream.info.owner.generation, stream.end_reason));
  if (stream.stage != Stage::kPending) {
    transport_->Revoke(endpoint);
  }
}

}  // namespace alloy::capture
