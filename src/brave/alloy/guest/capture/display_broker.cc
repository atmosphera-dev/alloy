// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/display_broker.h"

#include <utility>
#include <vector>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/task/bind_post_task.h"
#include "base/task/sequenced_task_runner.h"

namespace alloy::capture {

bool IsValidDisplaySelection(const DisplaySelection& selection,
                             bool audio_allowed) {
  // Values arrive from app and guest transports; reject unknown surfaces.
  const auto surface = static_cast<int>(selection.source.surface);
  return surface >= static_cast<int>(DisplaySurface::kMonitor) &&
         surface <= static_cast<int>(DisplaySurface::kBrowser) &&
         !selection.source.id.empty() &&
         (audio_allowed || !selection.with_audio);
}

DisplayConsent::DisplayConsent(bool audio_allowed, Answer answer)
    : audio_allowed_(audio_allowed), answer_(std::move(answer)) {}

DisplayConsent::~DisplayConsent() { Deny(); }

bool DisplayConsent::Allow(DisplaySelection selection) {
  if (!answer_ || !IsValidDisplaySelection(selection, audio_allowed_)) {
    return false;
  }
  std::move(answer_).Run(std::move(selection));
  return true;
}

void DisplayConsent::Deny() {
  if (answer_) {
    std::move(answer_).Run(std::nullopt);
  }
}

void DisplayConsent::Cancel() { answer_.Reset(); }

DisplayBroker::DisplayBroker(std::shared_ptr<DisplayProvider> provider,
                             std::unique_ptr<DisplayTransport> transport,
                             std::shared_ptr<CaptureViewOwner> owner,
                             bool audio_supported)
    : runner_(base::SequencedTaskRunner::GetCurrentDefault()),
      provider_(std::move(provider)),
      transport_(std::move(transport)),
      owner_(std::move(owner)),
      audio_supported_(audio_supported) {
  CHECK(provider_ && transport_ && owner_);
  view_closed_ = owner_->ObserveViewClosed(
      base::BindRepeating(&DisplayBroker::Unbind, base::Unretained(this),
                          CaptureEndReason::kViewClosed));
}

DisplayBroker::~DisplayBroker() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  CHECK(requests_.empty());
  CHECK(streams_.empty());
}

CaptureRelease DisplayBroker::Request(CaptureViewOwner::Document document,
                                      DisplayRequestInfo info,
                                      RequestReady ready) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || !owner_->IsLive(document)) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotAllowed));
    return {};
  }
  const auto endpoint = Endpoint::Create();
  auto admission = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->OnRequestEnded(endpoint);
        }
      });
  if (!admission) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotAllowed));
    return {};
  }
  info.owner = admission->owner;
  auto consent = std::make_shared<DisplayConsent>(
      info.audio_requested && audio_supported_,
      base::BindPostTask(runner_,
                         base::BindOnce(&DisplayBroker::OnConsent,
                                        weak_factory_.GetWeakPtr(), endpoint)));
  requests_.emplace(endpoint, RequestState{info.owner, admission->ticket,
                                           consent, std::move(ready)});
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<DisplayProvider> provider,
                           DisplayRequestInfo info,
                           std::shared_ptr<DisplayConsent> consent) {
                          provider->OnCaptureRequest(info, std::move(consent));
                        },
                        provider_, std::move(info), std::move(consent)));
  return CaptureRelease(base::BindOnce(&DisplayBroker::PageStop,
                                       weak_factory_.GetWeakPtr(), endpoint));
}

void DisplayBroker::OnConsent(Endpoint endpoint,
                              std::optional<DisplaySelection> selection) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto it = requests_.find(endpoint);
  if (it == requests_.end() || !owner_->referee().Pending(it->second.ticket)) {
    return;
  }
  auto& request = it->second;
  if (!selection) {
    request.outcome = CaptureRequestOutcome::kDenied;
    owner_->referee().Resolve(request.ticket,
                              guest::ViewReferee::Outcome::kFailed);
    return;
  }
  auto ready = std::move(request.ready);
  const auto document = request.owner.document;
  DisplayStreamInfo info{{}, std::move(selection->source), request.owner.request};
  request.outcome = CaptureRequestOutcome::kAdmitted;
  owner_->referee().Resolve(request.ticket,
                            guest::ViewReferee::Outcome::kDelivered);
  StartVideo(endpoint, document, std::move(info), std::move(ready));
}

void DisplayBroker::OnRequestEnded(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto retired = requests_.extract(endpoint);
  auto& request = retired.mapped();
  if (auto consent = request.consent.lock()) {
    consent->Cancel();
  }
  runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](std::shared_ptr<DisplayProvider> provider, uint64_t id,
             CaptureRequestOutcome outcome, CaptureEndReason cancel_reason) {
            provider->OnCaptureRequestEnded(id, outcome, cancel_reason);
          },
          provider_, request.owner.request, request.outcome,
          request.cancel_reason));
  if (request.ready) {
    runner_->PostTask(
        FROM_HERE,
        base::BindOnce(std::move(request.ready),
                       base::unexpected(CaptureStartFailure::kNotAllowed)));
  }
}

void DisplayBroker::StartVideo(Endpoint endpoint,
                               CaptureViewOwner::Document document,
                               DisplayStreamInfo info,
                               RequestReady ready) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto admission = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->OnTicketEnded(endpoint);
        }
      });
  if (!provider_ || !admission) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotAllowed));
    return;
  }
  info.owner = admission->owner;
  auto reply = base::MakeRefCounted<VideoStreamStart>(
      std::nullopt, runner_,
      base::BindOnce(&DisplayBroker::OnStartAnswer, weak_factory_.GetWeakPtr(),
                     endpoint));
  streams_.emplace(endpoint,
                   Stream{info, reply, std::move(ready), admission->ticket});
  // Keep start before end even if the stream retires before either runs.
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<DisplayProvider> provider,
                           DisplayStreamInfo info,
                           scoped_refptr<VideoStreamStart> reply) {
                          provider->OnVideoStreamStart(info, std::move(reply));
                        },
                        provider_, std::move(info), std::move(reply)));
}

void DisplayBroker::OnStartAnswer(Endpoint endpoint,
                                  VideoStreamStart::Result result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = streams_.find(endpoint);
  if (it == streams_.end() || it->second.stage != Stage::kPending) {
    return;
  }
  if (!result.has_value()) {
    End(endpoint, CaptureEndReason::kStartFailed, result.error());
    return;
  }
  auto& stream = it->second;
  stream.stage = Stage::kRegistering;
  transport_->Register(endpoint, stream.info, result.value(),
                       base::BindOnce(&DisplayBroker::OnRegistered,
                                      weak_factory_.GetWeakPtr(), endpoint));
}

void DisplayBroker::OnRegistered(Endpoint endpoint, bool registered) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = streams_.find(endpoint);
  if (it == streams_.end() || it->second.stage != Stage::kRegistering) {
    return;
  }
  if (!registered) {
    End(endpoint, CaptureEndReason::kStartFailed);
    return;
  }
  auto& stream = it->second;
  stream.stage = Stage::kLive;
  std::move(stream.ready).Run(Granted{endpoint, stream.info.source});
}

void DisplayBroker::PageStop(Endpoint endpoint, CaptureStopReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto request = requests_.find(endpoint);
  if (request != requests_.end() &&
      owner_->referee().Pending(request->second.ticket)) {
    request->second.cancel_reason = RequestCancelForPageStop(reason);
    owner_->referee().Resolve(request->second.ticket,
                              guest::ViewReferee::Outcome::kCancelled);
    return;
  }
  const auto it = streams_.find(endpoint);
  if (it != streams_.end()) {
    End(endpoint, StreamEndForPageStop(reason, it->second.stage == Stage::kLive));
  }
}

void DisplayBroker::Retire(Endpoint endpoint, CaptureEndReason reason) {
  End(endpoint, reason);
}

DisplayBroker::Endpoint DisplayBroker::FindStream(uint64_t stream_id) const {
  for (const auto& [endpoint, stream] : streams_) {
    if (stream.info.owner.generation == stream_id) {
      return endpoint;
    }
  }
  return {};
}

bool DisplayBroker::EndStream(uint64_t stream_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  if (endpoint.is_empty() ||
      !owner_->referee().Pending(streams_.at(endpoint).ticket)) {
    return false;
  }
  End(endpoint, CaptureEndReason::kRevoked);
  return true;
}

void DisplayBroker::RevokeDocument(CaptureViewOwner::Document document) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  RetireMatchingStreams(
      [document](const DisplayStreamInfo& info) {
        return info.owner.document == document;
      },
      CaptureEndReason::kRevoked);
}

bool DisplayBroker::DeviceError(uint64_t stream_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  if (endpoint.is_empty() || streams_.at(endpoint).stage != Stage::kLive ||
      !owner_->referee().Pending(streams_.at(endpoint).ticket)) {
    return false;
  }
  End(endpoint, CaptureEndReason::kDeviceError);
  return true;
}

void DisplayBroker::RequestRefresh(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = streams_.find(endpoint);
  if (!provider_ || it == streams_.end() || it->second.stage != Stage::kLive ||
      !owner_->referee().Pending(it->second.ticket)) {
    return;
  }
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<DisplayProvider> provider,
                           uint64_t id) { provider->OnRefreshRequested(id); },
                        provider_, it->second.info.owner.generation));
}

void DisplayBroker::Unbind(CaptureEndReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_) {
    return;
  }
  std::vector<guest::ViewReferee::Ticket> tickets;
  for (auto& [endpoint, request] : requests_) {
    if (owner_->referee().Pending(request.ticket)) {
      request.cancel_reason = reason;
      tickets.push_back(request.ticket);
    }
  }
  owner_->referee().RetireTickets(tickets);
  RetireMatchingStreams([](const DisplayStreamInfo&) { return true; }, reason);
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<DisplayProvider> provider) {
                          provider->OnUnbound();
                        },
                        std::move(provider_)));
}

void DisplayBroker::RetireMatchingStreams(
    base::FunctionRef<bool(const DisplayStreamInfo&)> matches,
    CaptureEndReason reason) {
  std::vector<guest::ViewReferee::Ticket> tickets;
  for (auto& [endpoint, stream] : streams_) {
    if (matches(stream.info) && owner_->referee().Pending(stream.ticket)) {
      stream.end_reason = reason;
      tickets.push_back(stream.ticket);
    }
  }
  owner_->referee().RetireTickets(tickets);
}

void DisplayBroker::End(Endpoint endpoint,
                        CaptureEndReason reason,
                        CaptureStartFailure failure) {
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

void DisplayBroker::OnTicketEnded(Endpoint endpoint) {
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
      FROM_HERE,
      base::BindOnce(
          [](std::shared_ptr<DisplayProvider> provider, uint64_t id,
             CaptureEndReason reason) { provider->OnStreamEnded(id, reason); },
          provider_, stream.info.owner.generation, stream.end_reason));
  if (stream.stage != Stage::kPending) {
    transport_->Revoke(endpoint);
  }
}

}  // namespace alloy::capture
