// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/question_lane.h"

#include <limits>
#include <optional>
#include <utility>

namespace alloy::guest::certificates {
namespace {
QuestionMessage MakeMessage(uint64_t handler,
                            const CertificateDecisions::Question& question) {
  const auto& [id, asker, error, can_accept] = question;
  return {.handler = handler,
          .id = id,
          .view = asker.view,
          .document = asker.page,
          .main_frame = asker.main_frame,
          .top_level_origin = asker.top_level_origin,
          .scheme = asker.scheme,
          .host = error.key.host,
          .port = error.key.port,
          .address = error.key.address ? error.key.address->ToString()
                                       : std::string(),
          .error = error.net_error,
          .cert_status = error.status,
          .can_accept = can_accept,
          .certificates = error.certificates};
}
}  // namespace

QuestionLane::QuestionLane(CertificateDecisions& decisions, Send send)
    : decisions_(decisions), send_(std::move(send)) {}

QuestionLane::~QuestionLane() {
  decisions_->SetHandler(nullptr);
}

bool QuestionLane::Call(const std::string& operation,
                        const std::string& payload) {
  if (operation == kSetHandlerOperation) {
    return SetHandler(payload);
  }
  return operation == kAnswerOperation && TakeAnswer(payload);
}

bool QuestionLane::SetHandler(const std::string& payload) {
  const auto handler = UnpackHandler(payload);
  if (!handler || (*handler && *handler <= last_handler_)) {
    return false;
  }
  // The open questions were the previous handler's. Nobody else can answer
  // them, so they are refused.
  handler_ = 0;
  decisions_->SetHandler(nullptr);
  if (*handler) {
    handler_ = last_handler_ = *handler;
    decisions_->SetHandler(this);
  }
  return true;
}

bool QuestionLane::TakeAnswer(const std::string& payload) {
  const auto answer = UnpackAnswer(payload);
  if (!answer) {
    return false;
  }
  // An ID that is no longer open was withdrawn on the way here, or never was.
  switch (answer->answer) {
    case Answer::kAccept:
      decisions_->Accept(answer->id);
      break;
    case Answer::kRefuse:
      decisions_->Refuse(answer->id, false);
      break;
    case Answer::kRefuseRestOfDocument:
      decisions_->Refuse(answer->id, true);
      break;
  }
  return true;
}

// static
bool QuestionLane::Fits(const Asker& asker, const Error& error) {
  constexpr uint64_t kLongest = std::numeric_limits<uint64_t>::max();
  return PackQuestion(MakeMessage(kLongest, {kLongest, asker, error, true}))
      .has_value();
}

void QuestionLane::OnQuestion(const CertificateDecisions::Question& question) {
  auto payload = PackQuestion(MakeMessage(handler_, question));
  if (payload) {
    send_.Run(kQuestionEvent, *std::move(payload));
  } else {
    decisions_->Refuse(question.id, false);
  }
}

void QuestionLane::OnWithdrawn(uint64_t id) {
  send_.Run(kWithdrawnEvent, PackWithdrawn({handler_, id}));
}

}  // namespace alloy::guest::certificates
