// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_DECISIONS_H_
#define BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_DECISIONS_H_

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/callback.h"
#include "base/functional/function_ref.h"
#include "base/memory/raw_ptr.h"
#include "net/base/hash_value.h"
#include "net/base/ip_address.h"
#include "net/cert/cert_status_flags.h"

class GURL;
namespace net {
class SSLInfo;
}

namespace alloy::guest::certificates {

// What an accept covers: this certificate, from this address, for this site.
struct Key {
  std::string host;  // Canonical.
  uint16_t port = 0;
  net::SHA256HashValue leaf = {};  // As received.
  // Empty when the connection's address is unknown. Matches only itself.
  std::optional<net::IPAddress> address;

  friend bool operator<(const Key& a, const Key& b);
  friend bool operator==(const Key& a, const Key& b);
};

// One certificate error, as the network service reported it.
struct Error {
  Key key;
  int net_error = 0;
  net::CertStatus status = 0;
  bool fatal = false;  // HSTS or pinning protects the host.
  // A certificate was received, and the app can be told about it in full.
  bool complete = false;
  std::vector<std::string> certificates;  // DER, as received, leaf first.
};

// What the network service reported. |fatal| is its word on HSTS and pinning.
Error MakeError(const GURL& url,
                int net_error,
                const net::SSLInfo& info,
                bool fatal);

// Who waits. |document| is the top-level document, or the navigation that will
// become it. A new navigation is therefore always a different document.
struct Asker {
  uint64_t view = 0;
  uint64_t document = 0;
  bool main_frame = false;
  // Only for the app, never part of a decision.
  uint64_t page = 0;             // The app's ID of the document.
  std::string scheme;            // Of the request.
  std::string top_level_origin;  // Empty for a main frame.
};

// False for errors that nobody may override, whatever the app answers.
bool CanAccept(const Error& error);

// Every decision about untrusted certificates in one guest session, in memory
// only. Without a handler all of them are refused. Knows neither the transport
// to the app nor Chromium's handlers. Lives on one sequence.
class CertificateDecisions {
 public:
  enum class Lifetime {
    kSession,   // An accept counts for every view of the session.
    kDocument,  // An accept ends with the document that asked.
  };
  // Runs exactly once: true continues the request, false refuses it.
  using Reply = base::OnceCallback<void(bool accepted)>;
  struct Question {
    uint64_t id = 0;
    Asker asker;
    Error error;
    // False: already refused, only reported. Its ID accepts no answer.
    bool can_accept = false;
  };
  class Handler {
   public:
    virtual void OnQuestion(const Question& question) = 0;
    // Nobody waits any more.
    virtual void OnWithdrawn(uint64_t id) = 0;

   protected:
    virtual ~Handler() = default;
  };

  explicit CertificateDecisions(Lifetime lifetime);
  CertificateDecisions(const CertificateDecisions&) = delete;
  CertificateDecisions& operator=(const CertificateDecisions&) = delete;
  ~CertificateDecisions();

  // Null refuses the open and all later questions. Accepted ones stay accepted.
  void SetHandler(Handler* handler);

  void Ask(const Asker& asker, const Error& error, Reply reply);
  // For requests without a document, which can't ask.
  bool IsAccepted(const Error& error) const;

  // Answers an open question. False for any other ID.
  bool Accept(uint64_t id);
  // Counts for every request it covers, also for those that wait for another
  // question. An accept can't bring them back.
  bool Refuse(uint64_t id, bool rest_of_document);

  // The site showed a valid certificate: what was accepted for it is over.
  void ForgetSite(const std::string& host, uint16_t port);
  void RetireDocument(uint64_t document);
  // |document| is now what |view| shows. The one before it may live on in the
  // back-forward cache, but its resources no longer wait or ask. Zero if the
  // view's page is gone.
  void ShowDocument(uint64_t view, uint64_t document);
  // Everything |view| was loading has ended.
  void StopView(uint64_t view);
  // The app does not know |view| yet. Its questions wait for ReleaseView.
  void HoldView(uint64_t view);
  void ReleaseView(uint64_t view);
  void CloseView(uint64_t view);
  void Close();

 private:
  struct Waiter {
    Asker asker;
    net::CertStatus errors;
    Reply reply;
  };
  struct Pending {
    uint64_t id = 0;  // Zero until the app was asked.
    // The one the app was told about. It may wait no longer, and its document is
    // zero once that is gone.
    Asker asker;
    uint64_t scope = 0;
    Error error;
    std::vector<Waiter> waiters;
  };
  struct Answered {
    Reply reply;
    bool accepted;
  };
  struct Report {
    Asker asker;
    Error error;
  };

  uint64_t ScopeOf(const Asker& asker) const;
  bool Covers(uint64_t scope, const Key& key, net::CertStatus errors) const;
  // The answer that needs no question, if there is one.
  std::optional<bool> Settled(const Asker& asker,
                              const Error& error,
                              net::CertStatus errors) const;
  bool Refused(const Asker& asker, const Key& key) const;
  // Tells the app about a request that was refused without a question.
  void Tell(const Asker& asker, const Error& error);
  // Ends everything of the askers that |gone| selects.
  void Drop(base::FunctionRef<bool(const Asker&)> gone);
  // A refusal also counts for requests that wait already, in every question,
  // whoever the app was told about.
  void TakeOutRefused();
  // Refuses the waiters that |ended| selects and withdraws empty questions.
  void TakeOut(base::FunctionRef<bool(const Asker&, const Key&)> ended);
  // Whether the app has an open question that names |view|. Waiting for the
  // answer to another view's question does not count.
  bool Busy(uint64_t view) const;
  // Asks the app wherever a view has no open question, main frames first.
  void Advance();
  static void Run(std::vector<Answered> answered);

  const Lifetime lifetime_;
  raw_ptr<Handler> handler_ = nullptr;
  bool closed_ = false;
  uint64_t next_id_ = 1;
  std::vector<Pending> pending_;  // Oldest first.
  // Accepted error bits by scope: zero for the session, or one document.
  std::map<std::pair<uint64_t, Key>, net::CertStatus> accepted_;
  std::map<uint64_t, std::set<Key>> refused_;
  std::set<uint64_t> refused_documents_;
  std::set<uint64_t> closed_views_;
  std::set<uint64_t> held_views_;
  std::vector<Report> held_reports_;
  std::map<uint64_t, uint64_t> shown_documents_;  // By view.
  std::set<uint64_t> replaced_documents_;
};

}  // namespace alloy::guest::certificates
#endif  // BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_DECISIONS_H_
