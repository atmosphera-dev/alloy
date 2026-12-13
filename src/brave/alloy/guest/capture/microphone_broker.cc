// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/microphone_broker.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/task/bind_post_task.h"
#include "base/task/sequenced_task_runner.h"

namespace alloy::capture {

CaptureStopReason MicrophoneRecordingEndReason(MicrophoneRecordingEnd end) {
  return end == MicrophoneRecordingEnd::kServiceLost
             ? CaptureStopReason::kDeviceError
             : CaptureStopReason::kDocumentEnded;
}

CaptureEndReason AudioRecordingEndReason(CaptureStopReason recorded,
                                         MicrophoneRecordingEnd end,
                                         bool live) {
  return StreamEndForPageStop(recorded != CaptureStopReason::kUnspecified
                                  ? recorded
                                  : MicrophoneRecordingEndReason(end),
                              live);
}

MicrophoneBroker::MicrophoneBroker(
    std::shared_ptr<CaptureViewOwner> owner,
    std::unique_ptr<MicrophoneTransport> transport)
    : runner_(base::SequencedTaskRunner::GetCurrentDefault()),
      owner_(std::move(owner)),
      transport_(std::move(transport)) {
  CHECK(owner_ && transport_);
  document_retirement_ = owner_->ObserveDocumentRetirement(base::BindRepeating(
      &MicrophoneBroker::RemoveDocumentGrants, weak_factory_.GetWeakPtr()));
  view_closed_ = owner_->ObserveViewClosed(base::BindRepeating(
      &MicrophoneBroker::OnViewClosed, weak_factory_.GetWeakPtr()));
}

MicrophoneBroker::~MicrophoneBroker() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // The view closes before releasing its reference; callbacks can reenter.
  CHECK(requests_.empty());
  CHECK(streams_.empty());
}

void MicrophoneBroker::OnViewClosed() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  closed_ = true;
  RetireAll(CaptureEndReason::kViewClosed);
}

void MicrophoneBroker::Close() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!closed_) {
    scoped_refptr<MicrophoneBroker> keep_alive(this);
    closed_ = true;
    RetireAll(CaptureEndReason::kViewClosed);
  }
}

MicrophoneBroker::Binding MicrophoneBroker::Bind(
    std::shared_ptr<MicrophoneProvider> provider) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_ || !provider) {
    return {};
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  Unbind(binding_);
  binding_ = Binding::Create();
  provider_ = std::move(provider);
  return binding_;
}

void MicrophoneBroker::Unbind(Binding binding) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || binding_ != binding) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  RetireAll(CaptureEndReason::kUnbound);
}

void MicrophoneBroker::RetireAll(CaptureEndReason reason) {
  if (!provider_) {
    return;
  }
  binding_ = {};
  catalog_.clear();
  grants_.clear();
  std::vector<guest::ViewReferee::Ticket> tickets;
  for (auto& [endpoint, request] : requests_) {
    if (owner_->referee().Pending(request.ticket)) {
      request.cancel_reason = reason;
      tickets.push_back(request.ticket);
    }
  }
  owner_->referee().RetireTickets(tickets);
  RetireMatchingStreams([](const Stream&) { return true; }, reason);
  // Every ending above was posted first, so OnUnbound comes last.
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<MicrophoneProvider> provider) {
                          provider->OnUnbound();
                        },
                        std::move(provider_)));
}

bool MicrophoneBroker::SetCatalog(Binding binding,
                                  std::vector<MicrophoneDevice> devices) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || binding_ != binding) {
    return false;
  }
  std::set<std::string> ids;
  for (const auto& device : devices) {
    if (device.id.empty() || !ids.insert(device.id).second ||
        (device.channels != 1 && device.channels != 2)) {
      return false;
    }
  }
  std::set<std::string> removed;
  for (const auto& existing : catalog_) {
    removed.insert(existing.catalog_id);
  }
  std::vector<Device> replacement;
  for (auto& device : devices) {
    const auto old = std::ranges::find_if(catalog_, [&device](const Device& d) {
      return d.provider_device.id == device.id &&
             d.provider_device.channels == device.channels;
    });
    auto catalog_id = old == catalog_.end() ? Binding::Create().ToString()
                                            : old->catalog_id;
    removed.erase(catalog_id);
    replacement.push_back({std::move(device), std::move(catalog_id)});
  }
  catalog_ = std::move(replacement);
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  RemoveGrants(removed);
  RetireMatchingStreams(
      [&removed](const Stream& stream) {
        return removed.contains(stream.catalog_id);
      },
      CaptureEndReason::kDeviceRemoved);
  return true;
}

std::vector<MicrophoneBroker::Entry> MicrophoneBroker::Catalog() const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  std::vector<Entry> entries;
  for (const auto& device : catalog_) {
    entries.push_back({device.catalog_id, device.provider_device.label,
                       device.provider_device.channels});
  }
  return entries;
}

void MicrophoneBroker::RemoveDocumentGrants(Document document) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  grants_.erase(document);
}

bool MicrophoneBroker::HasConsent(Document document,
                                  const std::string& catalog_id) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto found = grants_.find(document);
  return owner_->IsLive(document) && found != grants_.end() &&
         found->second.contains(catalog_id);
}

void MicrophoneBroker::RevokeGrants(Binding binding, Document document) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || binding_ != binding) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  grants_.erase(document);
  RetireMatchingStreams(
      [document](const Stream& stream) {
        return stream.info.owner.document == document;
      },
      CaptureEndReason::kRevoked);
}

CaptureRelease MicrophoneBroker::Request(Document document,
                                         MicrophoneRequestInfo info,
                                         Ready ready) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  std::vector<std::string> devices;
  for (const auto& id : info.candidates) {
    if (const auto* device = FindDevice(id)) {
      devices.push_back(device->provider_device.id);
    }
  }
  if (!provider_ || closed_ || !owner_->IsLive(document)) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotAllowed), {});
    return {};
  }
  if (devices.empty()) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotFound), {});
    return {};
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  const auto endpoint = Endpoint::Create();
  CaptureRelease release(base::BindOnce(&MicrophoneBroker::PageStop,
                                        weak_factory_.GetWeakPtr(), endpoint));
  // Grant reuse (decision 21) skips the provider's request.
  for (const auto& id : info.candidates) {
    if (HasConsent(document, id)) {
      StartStream(endpoint, document, *FindDevice(id), 0, std::move(ready));
      return release;
    }
  }
  auto admission = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->OnRequestEnded(endpoint);
        }
      });
  if (!admission) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotAllowed), {});
    return {};
  }
  info.owner = admission->owner;
  info.candidates = devices;
  auto consent = std::make_shared<DeviceConsent>(
      std::move(devices),
      base::BindPostTask(runner_, base::BindOnce(&MicrophoneBroker::OnConsent,
                                                 weak_factory_.GetWeakPtr(),
                                                 endpoint)));
  requests_.emplace(endpoint, RequestState{info.owner, admission->ticket,
                                           provider_, consent, std::move(ready)});
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<MicrophoneProvider> provider,
                           MicrophoneRequestInfo info,
                           std::shared_ptr<DeviceConsent> consent) {
                          provider->OnCaptureRequest(info, std::move(consent));
                        },
                        provider_, std::move(info), std::move(consent)));
  return release;
}

void MicrophoneBroker::OnConsent(Endpoint endpoint,
                                 std::optional<std::string> device) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto it = requests_.find(endpoint);
  if (it == requests_.end() || !owner_->referee().Pending(it->second.ticket)) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  auto& request = it->second;
  const Device* granted = device ? FindProviderDevice(*device) : nullptr;
  if (!granted || request.provider != provider_) {
    request.outcome = device ? CaptureRequestOutcome::kFailed
                             : CaptureRequestOutcome::kDenied;
    owner_->referee().Resolve(request.ticket,
                              guest::ViewReferee::Outcome::kFailed);
    return;
  }
  const auto document = request.owner.document;
  const auto request_id = request.owner.request;
  auto ready = std::move(request.ready);
  grants_[document].insert(granted->catalog_id);
  request.outcome = CaptureRequestOutcome::kAdmitted;
  owner_->referee().Resolve(request.ticket,
                            guest::ViewReferee::Outcome::kDelivered);
  StartStream(endpoint, document, *granted, request_id, std::move(ready));
}

void MicrophoneBroker::OnRequestEnded(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto retired = requests_.extract(endpoint);
  auto& request = retired.mapped();
  if (auto consent = request.consent.lock()) {
    consent->Cancel();
  }
  runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](std::shared_ptr<MicrophoneProvider> provider, uint64_t id,
             CaptureRequestOutcome outcome, CaptureEndReason cancel_reason) {
            provider->OnCaptureRequestEnded(id, outcome, cancel_reason);
          },
          request.provider, request.owner.request, request.outcome,
          request.cancel_reason));
  if (request.ready) {
    const auto failure = request.outcome == CaptureRequestOutcome::kFailed
                             ? CaptureStartFailure::kNotFound
                             : CaptureStartFailure::kNotAllowed;
    runner_->PostTask(FROM_HERE,
                      base::BindOnce(std::move(request.ready),
                                     base::unexpected(failure), std::string()));
  }
}

void MicrophoneBroker::StartStream(Endpoint endpoint,
                                   Document document,
                                   const Device& device,
                                   uint64_t request_id,
                                   Ready ready) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto admission = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->OnTicketEnded(endpoint);
        }
      });
  if (!provider_ || !admission) {
    std::move(ready).Run(base::unexpected(CaptureStartFailure::kNotAllowed), {});
    return;
  }
  const MicrophoneStreamInfo info{admission->owner, device.provider_device.id,
                                  device.provider_device.channels, request_id};
  auto reply = base::MakeRefCounted<AudioStreamStart>(
      info.channels, runner_,
      base::BindOnce(&MicrophoneBroker::OnStartAnswer,
                     weak_factory_.GetWeakPtr(), endpoint));
  Stream stream{info, device.catalog_id, provider_, reply, std::move(ready),
                admission->ticket};
  streams_.emplace(endpoint, std::move(stream));
  // Keep start before end even if the stream retires before either runs.
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<MicrophoneProvider> provider,
                           MicrophoneStreamInfo info,
                           scoped_refptr<AudioStreamStart> reply) {
                          provider->OnAudioStreamStart(info, std::move(reply));
                        },
                        provider_, info, std::move(reply)));
}

void MicrophoneBroker::OnStartAnswer(Endpoint endpoint,
                                     AudioStreamStart::Result result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* stream = FindLive(endpoint);
  if (!stream || stream->stage != Stage::kPending) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  if (!result.has_value()) {
    End(endpoint, CaptureEndReason::kStartFailed, result.error());
    return;
  }
  stream->stage = Stage::kRegistering;
  stream->packetizer = std::make_unique<AudioPacketizer>(result->channels);
  stream->packetizer->SetMuted(stream->muted);
  transport_->Register(
      endpoint, result->channels, result->capacity,
      {base::BindOnce(&MicrophoneBroker::OnRecordingStarted,
                      weak_factory_.GetWeakPtr(), endpoint),
       base::BindOnce(&MicrophoneBroker::OnRecordingEnded,
                      weak_factory_.GetWeakPtr(), endpoint)},
      base::BindOnce(&MicrophoneBroker::OnRegistered,
                     weak_factory_.GetWeakPtr(), endpoint));
  if (stream->muted) {
    transport_->SetMuted(endpoint, true);
  }
}

void MicrophoneBroker::OnRegistered(Endpoint endpoint, bool registered) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* stream = FindLive(endpoint);
  if (!stream || stream->stage != Stage::kRegistering) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  if (!registered) {
    End(endpoint, CaptureEndReason::kStartFailed);
    return;
  }
  stream->stage = Stage::kLive;
  std::move(stream->ready).Run(endpoint, stream->catalog_id);
}

void MicrophoneBroker::OnRecordingStarted(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (auto* stream = FindLive(endpoint);
      stream && stream->stage == Stage::kLive) {
    stream->recording = true;
  }
}

void MicrophoneBroker::OnRecordingEnded(Endpoint endpoint,
                                        MicrophoneRecordingEnd end) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (auto* stream = FindLive(endpoint)) {
    scoped_refptr<MicrophoneBroker> keep_alive(this);
    End(endpoint, AudioRecordingEndReason(stream->stop_reason, end,
                                          stream->stage == Stage::kLive));
  }
}

void MicrophoneBroker::PageStop(Endpoint endpoint, CaptureStopReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  auto request = requests_.find(endpoint);
  if (request != requests_.end() &&
      owner_->referee().Pending(request->second.ticket)) {
    request->second.cancel_reason = RequestCancelForPageStop(reason);
    owner_->referee().Resolve(request->second.ticket,
                              guest::ViewReferee::Outcome::kCancelled);
    return;
  }
  auto* stream = FindLive(endpoint);
  if (!stream) {
    return;
  }
  if (reason != CaptureStopReason::kUnspecified && stream->recording) {
    // Decision (d): the page's reason comes before the input pipe closes;
    // the recording end then retires the stream with it.
    if (stream->stop_reason == CaptureStopReason::kUnspecified) {
      stream->stop_reason = reason;
    }
    return;
  }
  End(endpoint, StreamEndForPageStop(reason, stream->stage == Stage::kLive));
}

AudioWriteResult MicrophoneBroker::WriteAudio(uint64_t stream_id,
                                              const float* interleaved,
                                              size_t frames,
                                              base::TimeTicks first_sample,
                                              uint32_t frames_lost_before) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  auto* stream = endpoint.is_empty() ? nullptr : FindLive(endpoint);
  if (!stream) {
    return AudioWriteResult::kEnded;
  }
  if (!stream->packetizer) {
    return AudioWriteResult::kInvalid;  // Before Started.
  }
  const size_t free = stream->recording ? transport_->FreeSlots(endpoint) : 0;
  std::vector<MicrophonePacket> packets;
  const auto result = stream->packetizer->Write(
      interleaved, frames, first_sample, frames_lost_before, free, &packets);
  for (auto& packet : packets) {
    transport_->Push(endpoint, std::move(packet));
  }
  return result;
}

bool MicrophoneBroker::PushAudio(uint64_t stream_id, MicrophonePacket packet) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  auto* stream = endpoint.is_empty() ? nullptr : FindLive(endpoint);
  return stream && stream->recording &&
         transport_->Push(endpoint, std::move(packet));
}

bool MicrophoneBroker::EndStream(uint64_t stream_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  auto* stream = endpoint.is_empty() ? nullptr : FindLive(endpoint);
  if (!stream) {
    return false;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  // A page can't silently capture again after the app's stop.
  if (auto grants = grants_.find(stream->info.owner.document);
      grants != grants_.end()) {
    grants->second.erase(stream->catalog_id);
  }
  End(endpoint, CaptureEndReason::kRevoked);
  return true;
}

bool MicrophoneBroker::DeviceError(uint64_t stream_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  auto* stream = endpoint.is_empty() ? nullptr : FindLive(endpoint);
  if (!stream || stream->stage != Stage::kLive) {
    return false;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  End(endpoint, CaptureEndReason::kDeviceError);
  return true;
}

bool MicrophoneBroker::ProtocolFault(uint64_t stream_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  if (endpoint.is_empty() || !FindLive(endpoint)) {
    return false;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  End(endpoint, CaptureEndReason::kProtocolFault);
  return true;
}

bool MicrophoneBroker::SetMuted(uint64_t stream_id, bool muted) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  auto* stream = endpoint.is_empty() ? nullptr : FindLive(endpoint);
  if (!stream) {
    return false;
  }
  stream->muted = muted;
  if (stream->packetizer) {
    stream->packetizer->SetMuted(muted);
  }
  if (stream->stage != Stage::kPending) {
    transport_->SetMuted(endpoint, muted);
  }
  return true;
}

const MicrophoneBroker::Device* MicrophoneBroker::FindDevice(
    const std::string& catalog_id) const {
  const auto found = std::ranges::find(catalog_, catalog_id, &Device::catalog_id);
  return found == catalog_.end() ? nullptr : &*found;
}

const MicrophoneBroker::Device* MicrophoneBroker::FindProviderDevice(
    const std::string& id) const {
  const auto found = std::ranges::find_if(
      catalog_, [&id](const Device& d) { return d.provider_device.id == id; });
  return found == catalog_.end() ? nullptr : &*found;
}

MicrophoneBroker::Stream* MicrophoneBroker::FindLive(Endpoint endpoint) {
  const auto found = streams_.find(endpoint);
  return found != streams_.end() &&
                 owner_->referee().Pending(found->second.ticket)
             ? &found->second
             : nullptr;
}

MicrophoneBroker::Endpoint MicrophoneBroker::FindStream(
    uint64_t stream_id) const {
  for (const auto& [endpoint, stream] : streams_) {
    if (stream.info.owner.generation == stream_id) {
      return endpoint;
    }
  }
  return {};
}

void MicrophoneBroker::End(Endpoint endpoint,
                           CaptureEndReason reason,
                           CaptureStartFailure failure) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* stream = FindLive(endpoint);
  if (!stream) {
    return;
  }
  stream->end_reason = reason;
  stream->failure = failure;
  owner_->referee().Resolve(stream->ticket,
                            guest::ViewReferee::Outcome::kCancelled);
}

void MicrophoneBroker::OnTicketEnded(Endpoint endpoint) {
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
                                     base::unexpected(stream.failure),
                                     std::string()));
  }
  const auto id = stream.info.owner.generation;
  // Read before the transport forgets the endpoint.
  stream.provider->OnAudioStreamAccounting(
      id, stream.end_reason, transport_->Accounting(endpoint),
      stream.packetizer ? stream.packetizer->pending_gap()
                        : MicrophonePacketGap());
  runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](std::shared_ptr<MicrophoneProvider> provider, uint64_t id,
             CaptureEndReason reason) { provider->OnStreamEnded(id, reason); },
          stream.provider, id, stream.end_reason));
  if (stream.stage != Stage::kPending) {
    transport_->Revoke(endpoint);
  }
}

void MicrophoneBroker::RetireMatchingStreams(
    base::FunctionRef<bool(const Stream&)> matches,
    CaptureEndReason reason) {
  std::vector<guest::ViewReferee::Ticket> tickets;
  for (auto& [endpoint, stream] : streams_) {
    if (matches(stream) && owner_->referee().Pending(stream.ticket)) {
      stream.end_reason = reason;
      tickets.push_back(stream.ticket);
    }
  }
  owner_->referee().RetireTickets(tickets);
}

void MicrophoneBroker::RemoveGrants(const std::set<std::string>& removed) {
  for (auto& [document, grants] : grants_) {
    std::erase_if(grants, [&removed](const std::string& id) {
      return removed.contains(id);
    });
  }
}

}  // namespace alloy::capture
