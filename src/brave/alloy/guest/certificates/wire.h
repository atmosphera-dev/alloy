// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CERTIFICATES_WIRE_H_
#define BRAVE_ALLOY_GUEST_CERTIFICATES_WIRE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace alloy::guest::certificates {

// Calls (app to guest). Both belong to the session, not to a view.
inline constexpr char kSetHandlerOperation[] = "set-handler";
inline constexpr char kAnswerOperation[] = "answer";
// Events (guest to app).
inline constexpr char kQuestionEvent[] = "question";
inline constexpr char kWithdrawnEvent[] = "withdrawn";

// Every handler of the app has a number that only rises. Zero is no handler.
// An event names the handler it is for, so none reaches a later one.
std::string PackHandler(uint64_t handler);
std::optional<uint64_t> UnpackHandler(const std::string& payload);

struct QuestionMessage {
  uint64_t handler = 0;
  uint64_t id = 0;  // Only rises.
  uint64_t view = 0;
  uint64_t document = 0;
  bool main_frame = false;
  std::string top_level_origin;
  std::string scheme;
  std::string host;
  uint16_t port = 0;
  std::string address;  // IP literal, or empty.
  int error = 0;
  uint32_t cert_status = 0;
  bool can_accept = false;
  std::vector<std::string> certificates;  // DER, leaf first.
  bool operator==(const QuestionMessage&) const = default;
};
// Nullopt if it does not fit into one control message.
std::optional<std::string> PackQuestion(const QuestionMessage& question);
std::optional<QuestionMessage> UnpackQuestion(const std::string& payload);

struct WithdrawnMessage {
  uint64_t handler = 0;
  uint64_t id = 0;
  bool operator==(const WithdrawnMessage&) const = default;
};
std::string PackWithdrawn(const WithdrawnMessage& withdrawn);
std::optional<WithdrawnMessage> UnpackWithdrawn(const std::string& payload);

enum class Answer { kAccept, kRefuse, kRefuseRestOfDocument };
struct AnswerMessage {
  uint64_t id = 0;
  Answer answer = Answer::kRefuse;
  bool operator==(const AnswerMessage&) const = default;
};
std::string PackAnswer(const AnswerMessage& answer);
std::optional<AnswerMessage> UnpackAnswer(const std::string& payload);

}  // namespace alloy::guest::certificates
#endif  // BRAVE_ALLOY_GUEST_CERTIFICATES_WIRE_H_
