// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CERTIFICATES_QUESTION_LANE_H_
#define BRAVE_ALLOY_GUEST_CERTIFICATES_QUESTION_LANE_H_

#include <cstdint>
#include <string>

#include "base/functional/callback.h"
#include "base/memory/raw_ref.h"
#include "brave/alloy/guest/certificates/certificate_decisions.h"
#include "brave/alloy/guest/certificates/wire.h"

namespace alloy::guest::certificates {

// Carries the questions of |decisions| to the app and its answers back.
class QuestionLane final : public CertificateDecisions::Handler {
 public:
  // Only queues the event. It must not call back or end the session.
  using Send =
      base::RepeatingCallback<void(std::string operation, std::string payload)>;

  // |decisions| outlives this and has no other handler.
  QuestionLane(CertificateDecisions& decisions, Send send);
  QuestionLane(const QuestionLane&) = delete;
  QuestionLane& operator=(const QuestionLane&) = delete;
  ~QuestionLane();

  // Runs one call of the app. False if it is malformed, which changes nothing.
  bool Call(const std::string& operation, const std::string& payload);

  // Whether the app can be told about |error| in full.
  static bool Fits(const Asker& asker, const Error& error);

  // CertificateDecisions::Handler:
  void OnQuestion(const CertificateDecisions::Question& question) override;
  void OnWithdrawn(uint64_t id) override;

 private:
  bool SetHandler(const std::string& payload);
  bool TakeAnswer(const std::string& payload);

  const raw_ref<CertificateDecisions> decisions_;
  const Send send_;
  uint64_t handler_ = 0;  // Zero without one.
  uint64_t last_handler_ = 0;
};

}  // namespace alloy::guest::certificates
#endif  // BRAVE_ALLOY_GUEST_CERTIFICATES_QUESTION_LANE_H_
