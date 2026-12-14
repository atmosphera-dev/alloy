// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/display_broker.h"

#include <algorithm>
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
  base::AutoLock lock(lock_);
  if (!answer_ || !IsValidDisplaySelection(selection, audio_allowed_)) {
    return false;
  }
  std::move(answer_).Run(std::move(selection));
  return true;
}

void DisplayConsent::Deny() {
  base::AutoLock lock(lock_);
  if (answer_) {
    std::move(answer_).Run(std::nullopt);
  }
}

void DisplayConsent::Cancel() {
  base::AutoLock lock(lock_);
  answer_.Reset();
}

DisplayBroker::DisplayBroker(std::shared_ptr<DisplayProvider> provider,
                             std::unique_ptr<DisplayTransport> transport,
                             std::shared_ptr<CaptureViewOwner> owner,
                             std::unique_ptr<MicrophoneTransport> audio_transport)
    : runner_(base::SequencedTaskRunner::GetCurrentDefault()),
      provider_(std::move(provider)),
      transport_(std::move(transport)),
      owner_(std::move(owner)),
      audio_transport_(std::move(audio_transport)) {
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
      info.audio_requested && audio_transport_ != nullptr,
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
  auto audio = info;
  audio.kind = DisplayStreamKind::kAudio;
  if (StartVideo(endpoint, document, std::move(info), std::move(ready)) &&
      selection->with_audio) {
    StartAudio(Endpoint::Create(), document, std::move(audio), endpoint);
  }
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

bool DisplayBroker::StartVideo(Endpoint endpoint,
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
    return false;
  }
  info.owner = admission->owner;
  auto reply = base::MakeRefCounted<VideoStreamStart>(
      std::nullopt, runner_,
      base::BindOnce(&DisplayBroker::OnStartAnswer, weak_factory_.GetWeakPtr(),
                     endpoint));
  Stream stream{info, reply, std::move(ready), admission->ticket};
  stream.video_front = transport_->MakeFront(endpoint, info);
  if (stream.video_front) {
    reply->AttachFront(stream.video_front);
  }
  streams_.emplace(endpoint, std::move(stream));
  // Keep start before end even if the stream retires before either runs.
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<DisplayProvider> provider,
                           DisplayStreamInfo info,
                           scoped_refptr<VideoStreamStart> reply) {
                          provider->OnVideoStreamStart(info, std::move(reply));
                        },
                        provider_, std::move(info), std::move(reply)));
  return true;
}

void DisplayBroker::StartAudio(Endpoint endpoint,
                               CaptureViewOwner::Document document,
                               DisplayStreamInfo info,
                               Endpoint video) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto admission = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->OnTicketEnded(endpoint);
        }
      });
  if (!admission) {
    End(video, CaptureEndReason::kStartFailed);
    return;
  }
  info.owner = admission->owner;
  auto reply = base::MakeRefCounted<AudioStreamStart>(
      runner_, base::BindOnce(&DisplayBroker::OnAudioStartAnswer,
                              weak_factory_.GetWeakPtr(), endpoint));
  Stream stream{info, nullptr, {}, admission->ticket};
  stream.sibling = video;
  stream.audio_reply = reply;
  stream.front = base::MakeRefCounted<AudioStreamFront>(
      runner_,
      base::BindRepeating(&DisplayBroker::OnFrontPackets,
                          weak_factory_.GetWeakPtr(), endpoint),
      /*publish_gaps=*/false);
  reply->AttachFront(stream.front);
  streams_.emplace(endpoint, std::move(stream));
  streams_.at(video).sibling = endpoint;
  runner_->PostTask(FROM_HERE,
                    base::BindOnce(
                        [](std::shared_ptr<DisplayProvider> provider,
                           DisplayStreamInfo info,
                           scoped_refptr<AudioStreamStart> reply) {
                          provider->OnAudioStreamStart(info, std::move(reply));
                        },
                        provider_, std::move(info), std::move(reply)));
}

void DisplayBroker::OnAudioStartAnswer(Endpoint endpoint,
                                       AudioStreamStart::Result result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* stream = FindLive(endpoint);
  if (!stream || stream->stage != Stage::kPending) {
    return;
  }
  if (!result.has_value()) {
    End(endpoint, CaptureEndReason::kStartFailed, result.error());
    return;
  }
  stream->stage = Stage::kRegistering;
  stream->front->Start(result->channels);
  audio_transport_->Register(
      endpoint, result->channels, result->capacity,
      {base::BindOnce(&DisplayBroker::OnRecordingStarted,
                      weak_factory_.GetWeakPtr(), endpoint),
       base::BindOnce(&DisplayBroker::OnRecordingEnded,
                      weak_factory_.GetWeakPtr(), endpoint),
       base::BindRepeating(&DisplayBroker::OnSlotFreed,
                           weak_factory_.GetWeakPtr(), endpoint)},
      base::BindOnce(&DisplayBroker::OnRegistered, weak_factory_.GetWeakPtr(),
                     endpoint));
  stream = FindLive(endpoint);
  if (stream && stream->muted) {
    audio_transport_->SetMuted(endpoint, true);
  }
}

void DisplayBroker::OnRecordingStarted(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (auto* stream = FindLive(endpoint);
      stream && stream->published && !stream->recording) {
    stream->recording = true;
    stream->front->AddFreeSlots(audio_transport_->FreeSlots(endpoint));
  }
}

void DisplayBroker::OnFrontPackets(Endpoint endpoint,
                                   std::vector<MicrophonePacket> packets,
                                   MicrophonePacketGap gap) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* stream = FindLive(endpoint);
  if (!stream || !stream->recording) {
    return;  // Ended: 2A (k), nothing more is delivered.
  }
  for (auto& packet : packets) {
    // A packet the transport refuses frees its slot again.
    if (!audio_transport_->Push(endpoint, std::move(packet))) {
      stream->front->AddFreeSlots(1);
    }
  }
}

void DisplayBroker::OnSlotFreed(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (auto* stream = FindLive(endpoint); stream && stream->recording) {
    stream->front->AddFreeSlots(1);
  }
}

void DisplayBroker::OnRecordingEnded(Endpoint endpoint,
                                     MicrophoneRecordingEnd end) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* stream = FindLive(endpoint);
  if (!stream) {
    return;
  }
  // The page's recorded reason wins; otherwise a closed stream means the
  // renderer went away and a lost AudioService is a device error.
  const auto reason = stream->stop_reason != CaptureStopReason::kUnspecified
                          ? stream->stop_reason
                          : MicrophoneRecordingEndReason(end);
  End(endpoint, StreamEndForPageStop(reason, stream->stage == Stage::kLive));
}

bool DisplayBroker::PushAudio(uint64_t stream_id, MicrophonePacket packet) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  auto* stream = endpoint.is_empty() ? nullptr : FindLive(endpoint);
  if (!stream || stream->info.kind != DisplayStreamKind::kAudio) {
    return false;
  }
  if (!stream->recording) {
    RecordPreRecordingDrop(&stream->pre_recording_gap,
                           &stream->pre_recording_drops, packet);
    return false;
  }
  AttachPreRecordingGap(&stream->pre_recording_gap, &packet);
  return audio_transport_->Push(endpoint, std::move(packet));
}

AudioWriteResult DisplayBroker::WriteAudio(uint64_t stream_id,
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
  if (stream->info.kind != DisplayStreamKind::kAudio) {
    return AudioWriteResult::kInvalid;  // Video.
  }
  return stream->front->Write(interleaved, frames, first_sample,
                              frames_lost_before);
}

DisplayBroker::Stream* DisplayBroker::FindLive(Endpoint endpoint) {
  const auto found = streams_.find(endpoint);
  return found != streams_.end() &&
                 owner_->referee().Pending(found->second.ticket)
             ? &found->second
             : nullptr;
}

CaptureRelease DisplayBroker::ReleaseFor(Endpoint endpoint) {
  return CaptureRelease(base::BindOnce(&DisplayBroker::PageStop,
                                       weak_factory_.GetWeakPtr(), endpoint));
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
                       stream.video_front,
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
  if (it->second.pending_device_error) {
    End(endpoint, CaptureEndReason::kDeviceError);
    return;
  }
  it->second.stage = Stage::kLive;
  Publish(it->second.info.kind == DisplayStreamKind::kVideo ? endpoint
                                                            : it->second.sibling);
}

void DisplayBroker::Publish(Endpoint video) {
  auto* stream = FindLive(video);
  auto* audio = stream && !stream->sibling.is_empty() ? FindLive(stream->sibling)
                                                      : nullptr;
  // Every stream of the request must be live before the page gets any.
  if (!stream || stream->stage != Stage::kLive || !stream->ready ||
      (!stream->sibling.is_empty() && (!audio || audio->stage != Stage::kLive))) {
    return;
  }
  stream->published = true;
  if (audio) {
    audio->published = true;
  }
  std::move(stream->ready)
      .Run(Granted{video, audio ? stream->sibling : Endpoint(),
                   stream->info.source});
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
  auto* stream = FindLive(endpoint);
  if (!stream) {
    return;
  }
  if (stream->info.kind == DisplayStreamKind::kAudio &&
      reason != CaptureStopReason::kUnspecified && stream->recording) {
    // The page's reason comes before the input pipe closes; the recording
    // end then retires the stream with it.
    if (stream->stop_reason == CaptureStopReason::kUnspecified) {
      stream->stop_reason = reason;
    }
    return;
  }
  End(endpoint, StreamEndForPageStop(reason, stream->stage == Stage::kLive));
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

uint32_t DisplayCaptureKind(DisplayStreamKind kind) {
  return kind == DisplayStreamKind::kVideo ? kCaptureKindDisplayVideo
                                           : kCaptureKindDisplayAudio;
}

void DisplayBroker::RevokeDocument(CaptureViewOwner::Document document,
                                   uint32_t kinds) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  RetireMatchingStreams(
      [document, kinds](const DisplayStreamInfo& info) {
        return info.owner.document == document &&
               (kinds & DisplayCaptureKind(info.kind));
      },
      CaptureEndReason::kRevoked);
}

bool DisplayBroker::DeviceError(uint64_t stream_id) {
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
  End(endpoint, CaptureEndReason::kDeviceError);
  return true;
}

bool DisplayBroker::SetAudioMuted(uint64_t stream_id, bool muted) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  auto* stream = endpoint.is_empty() ? nullptr : FindLive(endpoint);
  if (!stream || stream->info.kind != DisplayStreamKind::kAudio) {
    return false;
  }
  stream->muted = muted;
  stream->front->SetMuted(muted);
  if (stream->stage != Stage::kPending) {
    audio_transport_->SetMuted(endpoint, muted);
  }
  return true;
}

bool DisplayBroker::ProtocolFault(uint64_t stream_id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto endpoint = FindStream(stream_id);
  if (endpoint.is_empty() || !FindLive(endpoint)) {
    return false;
  }
  End(endpoint, CaptureEndReason::kProtocolFault);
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

bool DisplayBroker::HasActiveVideoStream(
    CaptureViewOwner::Document document) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!owner_->IsLive(document)) {
    return false;
  }
  return std::ranges::any_of(streams_, [document](const auto& entry) {
    const Stream& stream = entry.second;
    return stream.info.owner.document == document &&
           stream.info.kind == DisplayStreamKind::kVideo &&
           stream.stage == Stage::kLive;
  });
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
  // Before publication, claim both unpublished tickets synchronously so a
  // second queued start failure cannot overwrite the first failure's error.
  std::vector<guest::ViewReferee::Ticket> tickets{stream.ticket};
  if (!stream.published && !stream.sibling.is_empty()) {
    if (auto* sibling = FindLive(stream.sibling)) {
      sibling->end_reason = reason;
      sibling->failure = failure;
      tickets.push_back(sibling->ticket);
    }
  }
  if (tickets.size() == 1) {
    owner_->referee().Resolve(stream.ticket,
                              guest::ViewReferee::Outcome::kCancelled);
  } else {
    owner_->referee().RetireTickets(tickets);
  }
}

void DisplayBroker::OnTicketEnded(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto retired = streams_.extract(endpoint);
  if (retired.empty()) {
    return;
  }
  auto& stream = retired.mapped();
  if (stream.reply) {
    stream.reply->Cancel();
  }
  if (stream.front) {
    stream.front->End();
  }
  // Producers see ENDED from now on (v3 section 1, row 6).
  if (stream.video_front) {
    stream.video_front->End();
  }
  if (stream.audio_reply) {
    stream.audio_reply->Cancel();
  }
  if (!stream.published && !stream.sibling.is_empty()) {
    // Before publication the request's streams end together.
    runner_->PostTask(
        FROM_HERE, base::BindOnce(&DisplayBroker::End, weak_factory_.GetWeakPtr(),
                                  stream.sibling, stream.end_reason,
                                  stream.failure));
  }
  if (stream.ready) {
    runner_->PostTask(FROM_HERE,
                      base::BindOnce(std::move(stream.ready),
                                     base::unexpected(stream.failure)));
  }
  if (stream.info.kind == DisplayStreamKind::kAudio) {
    auto accounting = TakeAudioStreamAccounting(
        *audio_transport_, endpoint, stream.front.get());
    accounting.ingress.dropped_packets += stream.pre_recording_drops;
    provider_->OnAudioStreamAccounting(stream.info.owner.generation,
                                       stream.end_reason, accounting.ingress,
                                       accounting.app_pending);
  }
  runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](std::shared_ptr<DisplayProvider> provider, uint64_t id,
             CaptureEndReason reason) { provider->OnStreamEnded(id, reason); },
          provider_, stream.info.owner.generation, stream.end_reason));
  if (stream.stage != Stage::kPending) {
    if (stream.info.kind == DisplayStreamKind::kAudio) {
      audio_transport_->Revoke(endpoint);
    } else {
      transport_->Revoke(endpoint);
    }
  }
}

}  // namespace alloy::capture
