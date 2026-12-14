// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/capture_view_owner.h"

#include <utility>

#include "base/check.h"

namespace alloy::capture {

CaptureViewOwner::CaptureViewOwner(
    uint64_t view,
    std::shared_ptr<guest::ViewReferee> referee)
    : view_(view), referee_(std::move(referee)) {
  CHECK(view_ && referee_);
}

CaptureViewOwner::~CaptureViewOwner() = default;

CaptureViewOwner::Document CaptureViewOwner::OpenDocument() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  CHECK(++next_document_);
  documents_.insert(next_document_);
  return next_document_;
}

bool CaptureViewOwner::IsLive(Document document) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return documents_.contains(document);
}

std::optional<CaptureViewOwner::Admission> CaptureViewOwner::Admit(
    Document document,
    guest::ViewReferee::Effect end) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_ || !IsLive(document)) {
    return std::nullopt;
  }
  CHECK(++next_capture_);
  guest::Owner owner{view_, document, next_capture_, next_capture_};
  const auto ticket = referee_->AdmitCapture(owner, std::move(end));
  if (!ticket) {
    return std::nullopt;
  }
  return Admission{owner, ticket};
}

void CaptureViewOwner::RetireDocument(Document document) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (documents_.erase(document)) {
    // Disallow fresh admissions and grant use before any synchronous effects.
    referee_->RetireCaptureDocument(document);
    document_retired_.Notify(document);
  }
}

void CaptureViewOwner::CloseView() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!closed_) {
    closed_ = true;
    view_closed_.Notify();
  }
}

base::CallbackListSubscription CaptureViewOwner::ObserveViewClosed(
    base::RepeatingClosure callback) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return view_closed_.Add(std::move(callback));
}

base::CallbackListSubscription CaptureViewOwner::ObserveDocumentRetirement(
    base::RepeatingCallback<void(Document)> callback) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return document_retired_.Add(std::move(callback));
}

uint64_t CaptureViewOwner::catalog_generation() const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return catalog_generation_;
}

void CaptureViewOwner::AdvanceCatalogGeneration() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  CHECK(++catalog_generation_);
}

}  // namespace alloy::capture
