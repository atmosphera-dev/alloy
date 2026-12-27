// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/wire.h"

#include <limits>
#include <utility>

#include "brave/alloy/guest/protocol/session.h"
#include "brave/alloy/guest/session/extensions.h"

namespace alloy::guest::certificates {
namespace {
constexpr size_t kQuestionFields = 15;
constexpr size_t kFieldHeader = 4;  // PackFields' length of each field.

bool ReadFlag(const std::string& field, bool* value) {
  *value = field == "1";
  return field == "1" || field == "0";
}

template <typename T>
bool ReadNumber(const std::string& field, T* value) {
  uint64_t number = 0;
  if (!ParseUnsigned(field, &number) || number > std::numeric_limits<T>::max()) {
    return false;
  }
  *value = static_cast<T>(number);
  return true;
}

std::string PackPair(uint64_t first, const std::string& second) {
  std::string payload;
  PackFields({std::to_string(first), second}, &payload);
  return payload;
}
}  // namespace

std::string PackHandler(uint64_t handler) {
  return std::to_string(handler);
}

std::optional<uint64_t> UnpackHandler(const std::string& payload) {
  uint64_t handler = 0;
  return ParseUnsigned(payload, &handler) ? std::optional(handler)
                                          : std::nullopt;
}

std::optional<std::string> PackQuestion(const QuestionMessage& question) {
  std::string certificates;
  std::string payload;
  if (!PackFields(question.certificates, &certificates) ||
      !PackFields({std::to_string(question.handler), std::to_string(question.id),
                   std::to_string(question.view),
                   std::to_string(question.document),
                   question.main_frame ? "1" : "0", question.top_level_origin,
                   question.scheme, question.host, std::to_string(question.port),
                   question.address, std::to_string(question.error),
                   std::to_string(question.cert_status),
                   question.can_accept ? "1" : "0",
                   std::to_string(question.certificates.size()),
                   std::move(certificates)},
                  &payload) ||
      !FitsExtensionEnvelope(Feature::kCertificates, kQuestionEvent, payload)) {
    return std::nullopt;
  }
  return payload;
}

std::optional<QuestionMessage> UnpackQuestion(const std::string& payload) {
  std::vector<std::string> fields;
  QuestionMessage question;
  int64_t error = 0;
  uint64_t count = 0;
  if (!UnpackFields(payload, kQuestionFields, &fields) ||
      !ParseUnsigned(fields[0], &question.handler) || !question.handler ||
      !ParseUnsigned(fields[1], &question.id) || !question.id ||
      !ParseUnsigned(fields[2], &question.view) || !question.view ||
      !ParseUnsigned(fields[3], &question.document) ||
      !ReadFlag(fields[4], &question.main_frame) ||
      !ReadNumber(fields[8], &question.port) ||
      !ParseSigned(fields[10], &error) || error >= 0 ||
      error < std::numeric_limits<int>::min() ||
      !ReadNumber(fields[11], &question.cert_status) ||
      !ReadFlag(fields[12], &question.can_accept) ||
      !ParseUnsigned(fields[13], &count) ||
      count > fields[14].size() / kFieldHeader ||
      !UnpackFields(fields[14], count, &question.certificates) ||
      (question.can_accept && question.certificates.empty())) {
    return std::nullopt;
  }
  question.top_level_origin = std::move(fields[5]);
  question.scheme = std::move(fields[6]);
  question.host = std::move(fields[7]);
  question.address = std::move(fields[9]);
  question.error = static_cast<int>(error);
  return question;
}

std::string PackWithdrawn(const WithdrawnMessage& withdrawn) {
  return PackPair(withdrawn.handler, std::to_string(withdrawn.id));
}

std::optional<WithdrawnMessage> UnpackWithdrawn(const std::string& payload) {
  std::vector<std::string> fields;
  WithdrawnMessage withdrawn;
  if (!UnpackFields(payload, 2, &fields) ||
      !ParseUnsigned(fields[0], &withdrawn.handler) || !withdrawn.handler ||
      !ParseUnsigned(fields[1], &withdrawn.id) || !withdrawn.id) {
    return std::nullopt;
  }
  return withdrawn;
}

std::string PackAnswer(const AnswerMessage& answer) {
  switch (answer.answer) {
    case Answer::kAccept:
      return PackPair(answer.id, "accept");
    case Answer::kRefuse:
      return PackPair(answer.id, "refuse");
    case Answer::kRefuseRestOfDocument:
      return PackPair(answer.id, "refuse-document");
  }
}

std::optional<AnswerMessage> UnpackAnswer(const std::string& payload) {
  std::vector<std::string> fields;
  AnswerMessage answer;
  if (!UnpackFields(payload, 2, &fields) ||
      !ParseUnsigned(fields[0], &answer.id) || !answer.id) {
    return std::nullopt;
  }
  if (fields[1] == "accept") {
    answer.answer = Answer::kAccept;
  } else if (fields[1] == "refuse-document") {
    answer.answer = Answer::kRefuseRestOfDocument;
  } else if (fields[1] != "refuse") {
    return std::nullopt;
  }
  return answer;
}

}  // namespace alloy::guest::certificates
