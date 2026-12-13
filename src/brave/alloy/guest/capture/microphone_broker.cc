// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/microphone_broker.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"

namespace alloy::capture {

CaptureStopReason MicrophoneRecordingEndReason(MicrophoneRecordingEnd end) {
  return end == MicrophoneRecordingEnd::kServiceLost
             ? CaptureStopReason::kDeviceError
             : CaptureStopReason::kDocumentEnded;
}

MicrophoneBroker::MicrophoneBroker(
    std::shared_ptr<CaptureViewOwner> owner,
    std::unique_ptr<MicrophoneTransport> transport)
    : owner_(std::move(owner)), transport_(std::move(transport)) {
  CHECK(owner_ && transport_);
  document_retirement_ = owner_->ObserveDocumentRetirement(base::BindRepeating(
      &MicrophoneBroker::RemoveDocumentGrants, weak_factory_.GetWeakPtr()));
  view_closed_ = owner_->ObserveViewClosed(base::BindRepeating(
      &MicrophoneBroker::OnViewClosed, weak_factory_.GetWeakPtr()));
}

void MicrophoneBroker::OnViewClosed() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  for (const auto& [endpoint, session] : sessions_) {
    RecordStop(endpoint, CaptureStopReason::kViewClosed);
  }
  Close();
}

MicrophoneBroker::~MicrophoneBroker() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // The view closes before releasing its reference; callbacks can reenter.
  CHECK(sessions_.empty());
}

MicrophoneBroker::Binding MicrophoneBroker::Bind(
    std::shared_ptr<MicrophoneProvider> provider) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_ || !provider) {
    return {};
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  const auto binding = Binding::Create();
  binding_ = binding;
  auto previous = std::exchange(provider_, std::move(provider));
  catalog_.clear();
  grants_.clear();
  RetireSessions(nullptr, 0);
  return binding_ == binding ? binding : Binding();
}

void MicrophoneBroker::Unbind(Binding binding) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || binding_ != binding) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  auto previous = std::move(provider_);
  binding_ = {};
  catalog_.clear();
  grants_.clear();
  RetireSessions(nullptr, 0);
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
  RemoveGrants(removed);
  RetireSessions(&removed, 0);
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

void MicrophoneBroker::Revoke(Binding binding,
                              Document document,
                              const std::string& device) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!provider_ || binding_ != binding || !owner_->IsLive(document)) {
    return;
  }
  const auto found = std::ranges::find_if(catalog_, [&device](const Device& d) {
    return d.provider_device.id == device;
  });
  if (found != catalog_.end()) {
    const std::set<std::string> revoked{found->catalog_id};
    if (auto grants = grants_.find(document); grants != grants_.end()) {
      grants->second.erase(found->catalog_id);
    }
    RetireSessions(&revoked, document);
  }
}

void MicrophoneBroker::Request(Document document,
                               std::string origin,
                               const std::string& catalog_id,
                               Ready ready) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_ || !owner_->IsLive(document)) {
    std::move(ready).Run(Result::kRetired, {});
    return;
  }
  const Device* device = FindDevice(catalog_id);
  if (!device) {
    std::move(ready).Run(Result::kUnavailable, {});
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  const auto endpoint = Endpoint::Create();
  const auto admitted = owner_->Admit(
      document, [weak = weak_factory_.GetWeakPtr(), endpoint](auto) {
        if (weak) {
          weak->End(endpoint);
        }
      });
  if (!admitted) {
    std::move(ready).Run(Result::kRetired, {});
    return;
  }
  const auto [owner, ticket] = *admitted;
  auto provider = provider_;
  sessions_.emplace(endpoint, Session{owner, ticket, provider,
                                      device->provider_device.id, catalog_id,
                                      device->provider_device.channels,
                                      std::move(ready)});
  if (HasConsent(document, catalog_id)) {
    OnConsent(endpoint, true);
  } else {
    provider->RequestConsent(owner, std::move(origin), device->provider_device.id,
                             base::BindOnce(&MicrophoneBroker::OnConsent,
                                            weak_factory_.GetWeakPtr(), endpoint));
  }
}

void MicrophoneBroker::Start(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* session = FindLiveSession(endpoint);
  if (!session || session->stage != Stage::kRegistered) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  session->stage = Stage::kStarted;
  auto provider = session->provider;
  provider->StartWithFaultHandler(
      session->owner, session->device,
      base::BindRepeating(
          [](base::WeakPtr<MicrophoneBroker> broker, Endpoint endpoint,
             MicrophonePacket packet) {
            return broker && broker->OnSamples(endpoint, std::move(packet));
          },
          weak_factory_.GetWeakPtr(), endpoint),
      base::BindOnce(&MicrophoneBroker::OnProviderFault,
                     weak_factory_.GetWeakPtr(), endpoint));
}

void MicrophoneBroker::OnProviderFault(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (const auto* session = FindLiveSession(endpoint)) {
    scoped_refptr<MicrophoneBroker> keep_alive(this);
    owner_->referee().Resolve(session->ticket,
                              guest::ViewReferee::Outcome::kFailed);
  }
}

void MicrophoneBroker::Stop(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (const auto* session = FindLiveSession(endpoint)) {
    scoped_refptr<MicrophoneBroker> keep_alive(this);
    owner_->referee().Resolve(session->ticket,
                              guest::ViewReferee::Outcome::kCancelled);
  }
}

void MicrophoneBroker::RecordStop(Endpoint endpoint, CaptureStopReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (auto* session = FindLiveSession(endpoint);
      session && session->stop_reason == CaptureStopReason::kUnspecified) {
    session->stop_reason = reason;
  }
}

void MicrophoneBroker::ReleaseEndpoint(Endpoint endpoint,
                                       CaptureStopReason reason) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  RecordStop(endpoint, ResolvePageStopReason(reason));
  if (reason == CaptureStopReason::kUnspecified) {
    Stop(endpoint);
  }
}

void MicrophoneBroker::OnRecordingEnded(Endpoint endpoint,
                                        MicrophoneRecordingEnd end) {
  RecordStop(endpoint, MicrophoneRecordingEndReason(end));
  Stop(endpoint);
}

void MicrophoneBroker::Close() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!closed_) {
    scoped_refptr<MicrophoneBroker> keep_alive(this);
    closed_ = true;
    Unbind(binding_);
  }
}

const MicrophoneBroker::Device* MicrophoneBroker::FindDevice(
    const std::string& catalog_id) const {
  const auto found = std::ranges::find(catalog_, catalog_id, &Device::catalog_id);
  return found == catalog_.end() ? nullptr : &*found;
}

MicrophoneBroker::Session* MicrophoneBroker::FindLiveSession(Endpoint endpoint) {
  const auto found = sessions_.find(endpoint);
  return found == sessions_.end() ||
                 !owner_->referee().Pending(found->second.ticket)
             ? nullptr
             : &found->second;
}

void MicrophoneBroker::OnConsent(Endpoint endpoint, bool allowed) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* session = FindLiveSession(endpoint);
  if (!session || session->stage != Stage::kConsent) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  if (!allowed) {
    session->rejection = Result::kDenied;
    Stop(endpoint);
    return;
  }
  grants_[session->owner.document].insert(session->catalog_id);
  session->stage = Stage::kRegistering;
  transport_->Register(
      endpoint, session->channels, kDefaultAudioCapacity,
      {base::BindOnce(&MicrophoneBroker::Start, weak_factory_.GetWeakPtr(),
                      endpoint),
       base::BindOnce(&MicrophoneBroker::OnRecordingEnded,
                      weak_factory_.GetWeakPtr(), endpoint)},
      base::BindOnce(&MicrophoneBroker::OnRegistered,
                     weak_factory_.GetWeakPtr(), endpoint));
}

void MicrophoneBroker::OnRegistered(Endpoint endpoint, bool registered) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto* session = FindLiveSession(endpoint);
  if (!session || session->stage != Stage::kRegistering) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  if (!registered) {
    session->rejection = Result::kUnavailable;
    Stop(endpoint);
    return;
  }
  session->stage = Stage::kRegistered;
  auto ready = std::move(session->ready);
  std::move(ready).Run(Result::kAllowed, endpoint);
}

bool MicrophoneBroker::OnSamples(Endpoint endpoint, MicrophonePacket packet) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto* session = FindLiveSession(endpoint);
  if (!session || session->stage != Stage::kStarted) {
    return false;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  return transport_->Push(endpoint, std::move(packet));
}

void MicrophoneBroker::End(Endpoint endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto entry = sessions_.extract(endpoint);
  if (entry.empty()) {
    return;
  }
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  auto& session = entry.mapped();
  const auto ingress = transport_->Accounting(endpoint);
  if (session.stage != Stage::kConsent) {
    transport_->Revoke(endpoint);
  }
  session.provider->Retire(session.owner, session.stage == Stage::kStarted,
                           closed_, ingress,
                           owner_->IsLive(session.owner.document)
                               ? session.stop_reason
                               : CaptureStopReason::kDocumentEnded);
  if (session.ready) {
    std::move(session.ready).Run(session.rejection, {});
  }
}

void MicrophoneBroker::RetireSessions(const std::set<std::string>* removed,
                                      Document document) {
  scoped_refptr<MicrophoneBroker> keep_alive(this);
  std::vector<guest::ViewReferee::Ticket> tickets;
  for (const auto& [endpoint, session] : sessions_) {
    if ((!removed || removed->contains(session.catalog_id)) &&
        (!document || document == session.owner.document)) {
      tickets.push_back(session.ticket);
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
