// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/certificate_client.h"

#include <utility>

#include "base/containers/span.h"
#include "base/strings/string_number_conversions.h"
#include "crypto/hash.h"

namespace alloy::guest::certificates {

class CertificateClient::Request final : public AlloyGuestCertificateRequest {
 public:
  Request(std::weak_ptr<CertificateClient> client,
          std::shared_ptr<Open> open,
          QuestionMessage question)
      : client_(std::move(client)),
        open_(std::move(open)),
        question_(std::move(question)) {}
  ~Request() override { Send(Answer::kRefuse); }

  uint64_t GetId() override { return question_.id; }
  uint64_t GetViewId() override { return question_.view; }
  uint64_t GetDocumentId() override { return question_.document; }
  bool IsMainFrame() override { return question_.main_frame; }
  CefString GetTopLevelOrigin() override { return question_.top_level_origin; }
  CefString GetScheme() override { return question_.scheme; }
  CefString GetHost() override { return question_.host; }
  int GetPort() override { return question_.port; }
  CefString GetAddress() override { return question_.address; }
  int GetError() override { return question_.error; }
  uint32_t GetCertStatus() override { return question_.cert_status; }
  size_t GetCertificateCount() override {
    return question_.certificates.size();
  }
  CefRefPtr<CefBinaryValue> GetCertificate(size_t index) override {
    if (index >= question_.certificates.size()) {
      return nullptr;
    }
    const auto& certificate = question_.certificates[index];
    return CefBinaryValue::Create(certificate.data(), certificate.size());
  }
  CefString GetFingerprint() override {
    if (question_.certificates.empty()) {
      return CefString();
    }
    return base::HexEncodeLower(crypto::hash::Sha256(
        base::as_byte_span(question_.certificates.front())));
  }
  bool CanAccept() override { return question_.can_accept; }
  bool Accept() override {
    return question_.can_accept && Send(Answer::kAccept);
  }
  void Refuse(bool rest_of_document) override {
    Send(rest_of_document ? Answer::kRefuseRestOfDocument : Answer::kRefuse);
  }

 private:
  bool Send(Answer answer) {
    const auto client = client_.lock();
    return client && client->TakeAnswer(question_.id, *open_, answer);
  }

  const std::weak_ptr<CertificateClient> client_;
  const std::shared_ptr<Open> open_;
  const QuestionMessage question_;
  IMPLEMENT_REFCOUNTING(Request);
};

CertificateClient::CertificateClient(Send send) : send_(std::move(send)) {}
CertificateClient::~CertificateClient() = default;

bool CertificateClient::SetHandler(
    CefRefPtr<AlloyGuestCertificateHandler> handler) {
  // Swapped out under the lock and released after it.
  std::lock_guard lock(mutex_);
  const uint64_t id = handler ? last_handler_id_ + 1 : 0;
  if (closed_ || !send_(kSetHandlerOperation, PackHandler(id))) {
    return false;
  }
  for (auto& [question, open] : open_) {
    open->waiting = false;
  }
  open_.clear();
  handler_id_ = id;
  last_handler_id_ += handler ? 1 : 0;
  handler_.swap(handler);
  return true;
}

bool CertificateClient::Event(CefRefPtr<AlloyGuestSession> session,
                              const std::string& operation,
                              const std::string& payload) {
  if (operation == kQuestionEvent) {
    return Ask(std::move(session), payload);
  }
  return operation == kWithdrawnEvent && Withdraw(std::move(session), payload);
}

bool CertificateClient::Ask(CefRefPtr<AlloyGuestSession> session,
                            const std::string& payload) {
  auto question = UnpackQuestion(payload);
  if (!question) {
    return false;
  }
  CefRefPtr<AlloyGuestCertificateHandler> handler;
  auto open = std::make_shared<Open>();
  {
    std::lock_guard lock(mutex_);
    if (question->id <= last_question_) {
      return false;
    }
    last_question_ = question->id;
    if (closed_ || !handler_ || question->handler != handler_id_) {
      return true;  // The guest refuses it together with its handler.
    }
    handler = handler_;
    open->waiting = question->can_accept;
    if (open->waiting) {
      open_.emplace(question->id, open);
    }
  }
  handler->OnCertificateRequest(
      std::move(session),
      new Request(weak_from_this(), std::move(open), *std::move(question)));
  return true;
}

bool CertificateClient::Withdraw(CefRefPtr<AlloyGuestSession> session,
                                 const std::string& payload) {
  const auto withdrawn = UnpackWithdrawn(payload);
  if (!withdrawn) {
    return false;
  }
  CefRefPtr<AlloyGuestCertificateHandler> handler;
  {
    std::lock_guard lock(mutex_);
    if (withdrawn->id > last_question_) {
      return false;
    }
    const auto found = open_.find(withdrawn->id);
    if (found == open_.end()) {
      return true;  // The app's answer was on its way.
    }
    found->second->waiting = false;
    open_.erase(found);
    handler = handler_;
  }
  handler->OnCertificateRequestWithdrawn(std::move(session), withdrawn->id);
  return true;
}

void CertificateClient::Close(CefRefPtr<AlloyGuestSession> session) {
  CefRefPtr<AlloyGuestCertificateHandler> handler;
  std::map<uint64_t, std::shared_ptr<Open>> open;
  {
    std::lock_guard lock(mutex_);
    closed_ = true;
    handler_id_ = 0;
    handler.swap(handler_);
    open.swap(open_);
    for (auto& [id, request] : open) {
      request->waiting = false;
    }
  }
  for (const auto& [id, request] : open) {
    handler->OnCertificateRequestWithdrawn(session, id);
  }
}

bool CertificateClient::TakeAnswer(uint64_t id, Open& open, Answer answer) {
  std::lock_guard lock(mutex_);
  if (!std::exchange(open.waiting, false)) {
    return false;
  }
  open_.erase(id);
  return send_(kAnswerOperation, PackAnswer({id, answer}));
}

}  // namespace alloy::guest::certificates
