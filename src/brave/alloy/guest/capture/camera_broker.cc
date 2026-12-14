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
                          CaptureEndReason::kViewClosed));
}

CameraBroker::~CameraBroker() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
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

bool CameraBroker::HasAnyGrant(CaptureViewOwner::Document document) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto it = grants_.find(document);
  return owner_->IsLive(document) && it != grants_.end() &&
         !it->second.empty();
}

void CameraBroker::RevokeGrants(CaptureViewOwner::Document document) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  ForgetDocument(document);
  RetireMatchingStreams(
      [document](const CameraStreamInfo& info) {
        return info.owner.document == document;
      },
      CaptureEndReason::kRevoked);
}

void CameraBroker::RemoveDevice(const std::string& device) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  for (auto& entry : grants_) {
    entry.second.erase(device);
  }
  std::erase_if(grants_, [](const auto& entry) { return entry.second.empty(); });
  RetireMatchingStreams(
      [&device](const CameraStreamInfo& info) { return info.device == device; },
      CaptureEndReason::kDeviceRemoved);
}

void CameraBroker::CatalogReplaced(const std::vector<std::string>& removed) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  for (const auto& device : removed) {
    RemoveDevice(device);
  }
  owner_->AdvanceCatalogGeneration();
}

void CameraBroker::ForgetDocument(CaptureViewOwner::Document document) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  grants_.erase(document);
}

void CameraBroker::RetireMatchingStreams(
    base::FunctionRef<bool(const CameraStreamInfo&)> matches,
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

std::shared_ptr<DeviceRequestProvider> CameraBroker::request_provider() const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return provider_;
}

base::CallbackListSubscription CameraBroker::ObserveUnbind(
    base::RepeatingCallback<void(CaptureEndReason)> callback) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return unbinding_.Add(std::move(callback));
}

CameraBroker::Endpoint CameraBroker::StartRequested(
    CaptureViewOwner::Document document,
    CameraStreamInfo info,
    CaptureStreamObserver observer) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = Endpoint::Create();
  const auto admission =
      provider_ ? owner_->Admit(document,
                                [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
                                  if (weak) {
                                    weak->OnTicketEnded(endpoint);
                                  }
                                })
                : std::nullopt;
  if (!admission) {
    return {};
  }
  info.owner = admission->owner;
  auto stream = MakeStream(endpoint, info, std::move(observer),
                           admission->ticket);
  auto reply = stream.reply;
  streams_.emplace(endpoint, std::move(stream));
  // Keep start before end even if the adapter retires this stream before
  // either callback runs. Its answer will already be cancelled in that case.
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<CameraProvider> provider,
                           CameraStreamInfo info,
                           scoped_refptr<VideoStreamStart> reply) {
                          provider->OnStreamStart(info, std::move(reply));
                        },
                        provider_, std::move(info), std::move(reply)));
  return endpoint;
}

void CameraBroker::PageStop(Endpoint endpoint, CaptureStopReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = streams_.find(endpoint);
  if (it != streams_.end()) {
    End(endpoint,
        StreamEndForPageStop(reason, it->second.stage == Stage::kLive));
  }
}

void CameraBroker::Retire(Endpoint endpoint, CaptureEndReason reason) {
  End(endpoint, reason);
}

bool CameraBroker::Reconfigure(Endpoint endpoint,
                               const media::VideoCaptureFormat& requested) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = streams_.find(endpoint);
  if (it == streams_.end() || !owner_->referee().Pending(it->second.ticket) ||
      it->second.stage != Stage::kLive || !provider_) {
    return false;
  }
  const auto format = FindCameraFormat(it->second.info.formats, requested);
  if (!format || *format == it->second.info.requested_format) {
    return false;
  }
  auto info = it->second.info;
  info.requested_format = *format;
  // The page's track carries on: its observer moves to the new stream.
  auto observer = std::move(it->second.observer);
  it->second.keep_endpoint = true;
  End(endpoint, CaptureEndReason::kReconfigure);
  CHECK(!streams_.contains(endpoint));  // The referee retired it at once.
  const auto admission = owner_->Admit(
      info.owner.document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->OnTicketEnded(endpoint);
        }
      });
  if (!admission) {
    transport_->Revoke(endpoint);
    if (observer.ended) {
      runner_->PostTask(FROM_HERE,
                        base::BindOnce(std::move(observer.ended),
                                       CaptureEndReason::kDocumentEnded,
                                       CaptureStartFailure::kError));
    }
    return true;
  }
  info.owner = admission->owner;
  auto stream = MakeStream(endpoint, info, std::move(observer),
                           admission->ticket);
  auto reply = stream.reply;
  stream.reconfigured = true;
  streams_.emplace(endpoint, std::move(stream));
  // After the old stream's posted end.
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<CameraProvider> provider,
                           CameraStreamInfo info,
                           scoped_refptr<VideoStreamStart> reply) {
                          provider->OnStreamStart(info, std::move(reply));
                        },
                        provider_, std::move(info), std::move(reply)));
  return true;
}

void CameraBroker::Unbind(CaptureEndReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_) {
    return;
  }
  grants_.clear();
  // Pending requests end before the streams, and all before OnUnbound.
  unbinding_.Notify(reason);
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
  if (it == streams_.end() || !owner_->referee().Pending(it->second.ticket)) {
    return;
  }
  if (it->second.stage == Stage::kRegistering) {
    it->second.pending_device_error = true;
  } else if (it->second.stage == Stage::kLive) {
    End(endpoint, CaptureEndReason::kDeviceError);
  }
}

std::optional<CameraBroker::Endpoint> CameraBroker::FindStream(
    uint64_t stream_id) const {
  for (const auto& [endpoint, stream] : streams_) {
    if (stream.info.owner.generation == stream_id &&
        owner_->referee().Pending(stream.ticket)) {
      return endpoint;
    }
  }
  return std::nullopt;
}

bool CameraBroker::EndStream(uint64_t stream_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  if (!endpoint) {
    return false;
  }
  const auto& info = streams_.at(*endpoint).info;
  // A page can't silently capture again after the app's stop.
  if (auto grants = grants_.find(info.owner.document); grants != grants_.end()) {
    grants->second.erase(info.device);
    if (grants->second.empty()) {
      grants_.erase(grants);
    }
  }
  End(*endpoint, CaptureEndReason::kRevoked);
  return true;
}

bool CameraBroker::DeviceError(uint64_t stream_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  if (!endpoint) {
    return false;
  }
  auto& stream = streams_.at(*endpoint);
  if (stream.stage == Stage::kPending) {
    return false;
  }
  if (stream.stage == Stage::kRegistering) {
    if (stream.pending_device_error) {
      return false;
    }
    stream.pending_device_error = true;
    return true;
  }
  End(*endpoint, CaptureEndReason::kDeviceError);
  return true;
}

CameraBroker::Stream CameraBroker::MakeStream(
    Endpoint endpoint,
    const CameraStreamInfo& info,
    CaptureStreamObserver observer,
    guest::ViewReferee::Ticket ticket) {
  auto reply = base::MakeRefCounted<VideoStreamStart>(
      info.requested_format, runner_,
      base::BindOnce(&CameraBroker::OnStartAnswer, weak_factory_.GetWeakPtr(),
                     endpoint));
  Stream stream{info, reply, std::move(observer), ticket};
  stream.front = transport_->MakeFront(endpoint, info);
  if (stream.front) {
    reply->AttachFront(stream.front);
  }
  return stream;
}

void CameraBroker::OnStartAnswer(Endpoint endpoint,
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
  auto registered = base::BindOnce(&CameraBroker::OnRegistered,
                                   weak_factory_.GetWeakPtr(), endpoint);
  if (stream.reconfigured) {
    transport_->Reconfigure(endpoint, stream.info, result.value(),
                            stream.front, std::move(registered));
  } else {
    transport_->Register(endpoint, stream.info, result.value(), stream.front,
                         std::move(registered));
  }
}

void CameraBroker::OnRegistered(Endpoint endpoint, bool registered) {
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
  if (stream.pending_device_error) {
    End(endpoint, CaptureEndReason::kDeviceError);
    return;
  }
  stream.stage = Stage::kLive;
  if (stream.observer.live) {
    std::move(stream.observer.live).Run(endpoint);
  }
}

void CameraBroker::End(Endpoint endpoint,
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

void CameraBroker::OnTicketEnded(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto retired = streams_.extract(endpoint);
  if (retired.empty()) {
    return;
  }
  auto& stream = retired.mapped();
  stream.reply->Cancel();
  // Producers see ENDED from now on (v3 section 1, row 6).
  if (stream.front) {
    stream.front->End();
  }
  if (stream.observer.ended) {
    runner_->PostTask(FROM_HERE, base::BindOnce(std::move(stream.observer.ended),
                                                stream.end_reason,
                                                stream.failure));
  }
  runner_->PostTask(
      FROM_HERE, base::BindOnce(
                     [](std::shared_ptr<CameraProvider> provider, uint64_t id,
                        CaptureEndReason reason) {
                       provider->OnStreamEnded(id, reason);
                     },
                     provider_, stream.info.owner.generation, stream.end_reason));
  // A reconfigured stream's endpoint was registered before it started.
  if ((stream.stage != Stage::kPending || stream.reconfigured) &&
      !stream.keep_endpoint) {
    transport_->Revoke(endpoint);
  }
}

}  // namespace alloy::capture
