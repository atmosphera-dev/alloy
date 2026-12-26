// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_CLIENT_H_
#define BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_CLIENT_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "brave/alloy/guest/certificates/wire.h"
#include "cef/include/alloy/alloy_guest_certificates.h"
#include "cef/include/alloy/alloy_guest_session.h"

namespace alloy::guest::certificates {

// One session's questions on the app side. Every question that reached the app
// ends once: with an answer, or withdrawn.
class CertificateClient final
    : public std::enable_shared_from_this<CertificateClient> {
 public:
  // Queues one call to the guest. False once the session no longer takes any.
  // It must not call back.
  using Send = std::function<bool(std::string operation, std::string payload)>;
  explicit CertificateClient(Send send);
  ~CertificateClient();

  // Any thread. The open questions of the previous handler are refused.
  bool SetHandler(CefRefPtr<AlloyGuestCertificateHandler> handler);

  // On the client sequence. False if the guest broke the protocol.
  bool Event(CefRefPtr<AlloyGuestSession> session,
             const std::string& operation,
             const std::string& payload);
  // On the client sequence: the session ends, and with it every question.
  void Close(CefRefPtr<AlloyGuestSession> session);

 private:
  class Request;
  // Whether a request still waits for its one answer.
  struct Open {
    bool waiting = true;
  };

  bool Ask(CefRefPtr<AlloyGuestSession> session, const std::string& payload);
  bool Withdraw(CefRefPtr<AlloyGuestSession> session,
                const std::string& payload);
  bool TakeAnswer(uint64_t id, Open& open, Answer answer);

  const Send send_;
  // Held while sending, so that calls leave in the order of the decisions.
  // References of the app are released outside of it, because that can answer.
  std::mutex mutex_;
  CefRefPtr<AlloyGuestCertificateHandler> handler_;
  uint64_t handler_id_ = 0;
  uint64_t last_handler_id_ = 0;
  uint64_t last_question_ = 0;
  bool closed_ = false;
  std::map<uint64_t, std::shared_ptr<Open>> open_;
};

}  // namespace alloy::guest::certificates
#endif  // BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_CLIENT_H_
