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

AudioStreamAccounting TakeAudioStreamAccounting(
    const MicrophoneTransport& transport,
    base::UnguessableToken endpoint,
    const AudioStreamFront* front) {
  return {transport.Accounting(endpoint),
          front ? front->pending_gap() : MicrophonePacketGap()};
}

void RecordPreRecordingDrop(MicrophonePacketGap* pending_gap,
                            uint64_t* dropped,
                            const MicrophonePacket& packet) {
  ++(*dropped);
  pending_gap->Accumulate({packet.gap_duration, packet.gap_count});
  pending_gap->Accumulate(
      {base::Seconds(1) * kAudioPacketFrames / kAudioSampleRate, 1});
}

void AttachPreRecordingGap(MicrophonePacketGap* pending_gap,
                           MicrophonePacket* packet) {
  if (!pending_gap->count) {
    return;
  }
  MicrophonePacketGap combined = std::exchange(*pending_gap, {});
  combined.Accumulate({packet->gap_duration, packet->gap_count});
  packet->gap_duration = combined.duration;
  packet->gap_count = combined.count;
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
  if (closed_) {
    return {};
  }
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
  auto provider = std::move(provider_);
  const bool had_devices = !catalog_.empty();
  binding_ = {};
  catalog_.clear();
  grants_.clear();
  reference_ = nullptr;
  // Pending requests end before the streams, and all before OnUnbound.
  unbinding_.Notify(reason);
  RetireMatchingStreams([](const Stream&) { return true; }, reason);
  if (had_devices) {
    catalog_changed_.Notify(std::vector<Entry>{});
  }
  // Every ending above was posted first, so OnUnbound comes last.
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<MicrophoneProvider> provider) {
                          provider->OnUnbound();
                        },
                        std::move(provider)));
}

bool HasVisibleMicrophoneCatalogChanged(
    base::span<const MicrophoneBroker::Entry> before,
    base::span<const MicrophoneBroker::Entry> after) {
  return !std::ranges::equal(
      before, after,
      [](const MicrophoneBroker::Entry& a, const MicrophoneBroker::Entry& b) {
        return a.id == b.id && a.label == b.label;
      });
}

bool IsValidMicrophoneCatalog(base::span<const MicrophoneDevice> devices) {
  std::set<std::string> ids;
  for (const auto& device : devices) {
    if (device.id.empty() || !ids.insert(device.id).second ||
        (device.channels != 1 && device.channels != 2)) {
      return false;
    }
  }
  return true;
}

bool MicrophoneBroker::SetCatalog(Binding binding,
                                  std::vector<MicrophoneDevice> devices) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || binding_ != binding || !IsValidMicrophoneCatalog(devices)) {
    return false;
  }
  const auto before = Catalog();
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
  owner_->AdvanceCatalogGeneration();
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  RemoveGrants(removed);
  RetireMatchingStreams(
      [&removed](const Stream& stream) {
        return removed.contains(stream.catalog_id);
      },
      CaptureEndReason::kDeviceRemoved);
  const auto after = Catalog();
  if (HasVisibleMicrophoneCatalogChanged(before, after)) {
    catalog_changed_.Notify(after);
  }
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

bool MicrophoneBroker::HasAnyGrant(Document document) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto found = grants_.find(document);
  return owner_->IsLive(document) && found != grants_.end() &&
         !found->second.empty();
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

bool MicrophoneBroker::SetPlayoutReference(
    Binding binding,
    scoped_refptr<PlayoutReference> reference) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || binding_ != binding) {
    return false;
  }
  reference_ = std::move(reference);
  const auto id = reference_ ? reference_->id() : base::UnguessableToken();
  for (const auto& [endpoint, stream] : streams_) {
    if (stream.stage != Stage::kPending) {
      transport_->SetReference(endpoint, id);
    }
  }
  return true;
}

std::shared_ptr<DeviceRequestProvider> MicrophoneBroker::request_provider()
    const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return closed_ ? nullptr : provider_;
}

std::string MicrophoneBroker::ProviderId(const std::string& catalog_id) const {
  const auto* device = FindDevice(catalog_id);
  return device ? device->provider_device.id : std::string();
}

std::string MicrophoneBroker::CatalogId(const std::string& provider_id) const {
  const auto* device = FindProviderDevice(provider_id);
  return device ? device->catalog_id : std::string();
}

bool MicrophoneBroker::Grant(Document document, const std::string& catalog_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || !owner_->IsLive(document) || !FindDevice(catalog_id)) {
    return false;
  }
  grants_[document].insert(catalog_id);
  return true;
}

base::CallbackListSubscription MicrophoneBroker::ObserveUnbind(
    base::RepeatingCallback<void(CaptureEndReason)> callback) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return unbinding_.Add(std::move(callback));
}

base::CallbackListSubscription MicrophoneBroker::ObserveCatalogChanged(
    base::RepeatingCallback<void(const std::vector<Entry>&)> callback) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return catalog_changed_.Add(std::move(callback));
}

MicrophoneBroker::Endpoint MicrophoneBroker::StartRequested(
    Document document,
    const std::string& catalog_id,
    uint64_t request_id,
    CaptureStreamObserver observer) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto* device = FindDevice(catalog_id);
  const auto endpoint = Endpoint::Create();
  const auto admission =
      provider_ && device && !closed_
          ? owner_->Admit(document,
                          [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
                            if (weak) {
                              weak->OnTicketEnded(endpoint);
                            }
                          })
          : std::nullopt;
  if (!admission) {
    return {};
  }
  const MicrophoneStreamInfo info{admission->owner, device->provider_device.id,
                                  device->provider_device.channels, request_id};
  auto reply = base::MakeRefCounted<AudioStreamStart>(
      info.channels, runner_,
      base::BindOnce(&MicrophoneBroker::OnStartAnswer,
                     weak_factory_.GetWeakPtr(), endpoint));
  Stream stream{info, device->catalog_id, provider_, reply, std::move(observer),
                admission->ticket};
  stream.front = base::MakeRefCounted<AudioStreamFront>(
      runner_,
      base::BindRepeating(&MicrophoneBroker::OnFrontPackets,
                          weak_factory_.GetWeakPtr(), endpoint),
      /*publish_gaps=*/false);
  reply->AttachFront(stream.front);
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
  return endpoint;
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
  stream->front->Start(result->channels);
  transport_->Register(
      endpoint, result->channels, result->capacity,
      {base::BindOnce(&MicrophoneBroker::OnRecordingStarted,
                      weak_factory_.GetWeakPtr(), endpoint),
       base::BindOnce(&MicrophoneBroker::OnRecordingEnded,
                      weak_factory_.GetWeakPtr(), endpoint),
       base::BindRepeating(&MicrophoneBroker::OnSlotFreed,
                           weak_factory_.GetWeakPtr(), endpoint)},
      base::BindOnce(&MicrophoneBroker::OnRegistered,
                     weak_factory_.GetWeakPtr(), endpoint));
  stream = FindLive(endpoint);
  if (!stream) {
    return;
  }
  if (stream->muted) {
    transport_->SetMuted(endpoint, true);
  }
  if (reference_) {
    transport_->SetReference(endpoint, reference_->id());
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
  if (stream->pending_device_error) {
    End(endpoint, CaptureEndReason::kDeviceError);
    return;
  }
  stream->stage = Stage::kLive;
  std::move(stream->observer.live).Run(endpoint);
}

void MicrophoneBroker::OnRecordingStarted(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (auto* stream = FindLive(endpoint);
      stream && stream->stage == Stage::kLive && !stream->recording) {
    stream->recording = true;
    stream->front->AddFreeSlots(transport_->FreeSlots(endpoint));
  }
}

void MicrophoneBroker::OnFrontPackets(Endpoint endpoint,
                                      std::vector<MicrophonePacket> packets,
                                      MicrophonePacketGap gap) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* stream = FindLive(endpoint);
  if (!stream || !stream->recording) {
    return;  // Ended: 2A (k), nothing more is delivered.
  }
  for (auto& packet : packets) {
    // A packet the transport refuses frees its slot again.
    if (!transport_->Push(endpoint, std::move(packet))) {
      stream->front->AddFreeSlots(1);
    }
  }
}

void MicrophoneBroker::OnSlotFreed(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (auto* stream = FindLive(endpoint); stream && stream->recording) {
    stream->front->AddFreeSlots(1);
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
  return stream->front->Write(interleaved, frames, first_sample,
                              frames_lost_before);
}

bool MicrophoneBroker::PushAudio(uint64_t stream_id, MicrophonePacket packet) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  auto* stream = endpoint.is_empty() ? nullptr : FindLive(endpoint);
  if (!stream) {
    return false;
  }
  if (!stream->recording) {
    RecordPreRecordingDrop(&stream->pre_recording_gap,
                           &stream->pre_recording_drops, packet);
    return false;
  }
  AttachPreRecordingGap(&stream->pre_recording_gap, &packet);
  return transport_->Push(endpoint, std::move(packet));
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
  if (!stream || stream->stage == Stage::kPending) {
    return false;
  }
  if (stream->stage == Stage::kRegistering) {
    if (stream->pending_device_error) {
      return false;
    }
    stream->pending_device_error = true;
    return true;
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
  stream->front->SetMuted(muted);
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
  stream.front->End();
  if (stream.observer.ended) {
    runner_->PostTask(FROM_HERE, base::BindOnce(std::move(stream.observer.ended),
                                                stream.end_reason,
                                                stream.failure));
  }
  const auto id = stream.info.owner.generation;
  auto accounting = TakeAudioStreamAccounting(*transport_, endpoint,
                                              stream.front.get());
  accounting.ingress.dropped_packets += stream.pre_recording_drops;
  stream.provider->OnAudioStreamAccounting(id, stream.end_reason,
                                           accounting.ingress,
                                           accounting.app_pending);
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
