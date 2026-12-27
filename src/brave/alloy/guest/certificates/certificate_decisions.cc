// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/certificate_decisions.h"

#include <algorithm>
#include <tuple>

#include "base/check.h"
#include "net/base/net_errors.h"
#include "net/cert/x509_certificate.h"
#include "net/cert/x509_util.h"
#include "net/ssl/ssl_info.h"
#include "url/gurl.h"

namespace alloy::guest::certificates {
namespace {
// Chromium lets these pass once a caller continues, so they are listed here.
constexpr net::CertStatus kNeverAcceptable =
    net::CERT_STATUS_REVOKED | net::CERT_STATUS_PINNED_KEY_MISSING |
    net::CERT_STATUS_KNOWN_INTERCEPTION_BLOCKED;

net::CertStatus ErrorBits(net::CertStatus status) {
  return status & net::CERT_STATUS_ALL_ERRORS;
}
}  // namespace

bool operator<(const Key& a, const Key& b) {
  return std::tie(a.host, a.port, a.leaf, a.address) <
         std::tie(b.host, b.port, b.leaf, b.address);
}

bool operator==(const Key& a, const Key& b) {
  return std::tie(a.host, a.port, a.leaf, a.address) ==
         std::tie(b.host, b.port, b.leaf, b.address);
}

Error MakeError(const GURL& url,
                int net_error,
                const net::SSLInfo& info,
                bool fatal) {
  Error error;
  error.key.host = url.GetHost();
  error.key.port = static_cast<uint16_t>(url.EffectiveIntPort());
  error.key.address = info.cert_error_peer;
  error.net_error = net_error;
  error.status = info.cert_status;
  error.fatal = fatal || info.is_fatal_cert_error;
  // The certificate as received, not the chain that was built from it.
  if (info.unverified_cert && url.SchemeIsCryptographic() && url.has_host()) {
    error.key.leaf = net::X509Certificate::CalculateFingerprint256(
        info.unverified_cert->cert_buffer());
    for (const auto& received : info.unverified_cert->cert_buffers()) {
      error.certificates.emplace_back(
          net::x509_util::CryptoBufferAsStringPiece(received.get()));
    }
    error.complete = true;
  }
  return error;
}

bool CanAccept(const Error& error) {
  return error.complete && !error.fatal &&
         net::IsCertificateError(error.net_error) &&
         error.net_error != net::ERR_CERT_REVOKED &&
         error.net_error != net::ERR_SSL_PINNED_KEY_NOT_IN_CERT_CHAIN &&
         error.net_error != net::ERR_CERT_KNOWN_INTERCEPTION_BLOCKED &&
         ErrorBits(error.status) && !(error.status & kNeverAcceptable);
}

CertificateDecisions::CertificateDecisions(Lifetime lifetime)
    : lifetime_(lifetime) {}

CertificateDecisions::~CertificateDecisions() {
  handler_ = nullptr;
  Close();
}

uint64_t CertificateDecisions::ScopeOf(const Asker& asker) const {
  return lifetime_ == Lifetime::kSession ? 0 : asker.document;
}

bool CertificateDecisions::Covers(uint64_t scope,
                                  const Key& key,
                                  net::CertStatus errors) const {
  const auto found = accepted_.find({scope, key});
  return found != accepted_.end() && !(errors & ~found->second);
}

std::optional<bool> CertificateDecisions::Settled(
    const Asker& asker,
    const Error& error,
    net::CertStatus errors) const {
  if (closed_ || !asker.view || !asker.document ||
      closed_views_.contains(asker.view) ||
      (!asker.main_frame && replaced_documents_.contains(asker.document)) ||
      !CanAccept(error) ||
      Refused(asker, error.key)) {
    return false;
  }
  if (Covers(ScopeOf(asker), error.key, errors)) {
    return true;
  }
  return handler_ ? std::nullopt : std::optional<bool>(false);
}

bool CertificateDecisions::Refused(const Asker& asker, const Key& key) const {
  if (refused_documents_.contains(asker.document)) {
    return true;
  }
  const auto found = refused_.find(asker.document);
  return found != refused_.end() && found->second.contains(key);
}

void CertificateDecisions::SetHandler(Handler* handler) {
  handler_ = handler;
  if (!handler_) {
    Drop([](const Asker&) { return true; });
  }
}

void CertificateDecisions::Ask(const Asker& asker,
                               const Error& error,
                               Reply reply) {
  const auto errors = ErrorBits(error.status);
  if (const auto settled = Settled(asker, error, errors)) {
    // The app hears once per document of an error it can't override, after the
    // request was refused.
    const bool report = handler_ && !closed_ && asker.view && asker.document &&
                        !closed_views_.contains(asker.view) &&
                        !CanAccept(error) && !Refused(asker, error.key);
    if (report) {
      refused_[asker.document].insert(error.key);
    }
    std::move(reply).Run(*settled);
    if (report) {
      TakeOutRefused();
      Tell(asker, error);
    }
    return;
  }
  const auto scope = ScopeOf(asker);
  auto same = std::ranges::find_if(pending_, [&](const Pending& pending) {
    return pending.scope == scope && pending.error.key == error.key &&
           !(errors & ~ErrorBits(pending.error.status));
  });
  if (same == pending_.end()) {
    pending_.push_back({0, {}, scope, error, {}});
    same = std::prev(pending_.end());
  }
  same->waiters.push_back({asker, errors, std::move(reply)});
  Advance();
}

void CertificateDecisions::Tell(const Asker& asker, const Error& error) {
  if (held_views_.contains(asker.view)) {
    held_reports_.push_back({asker, error});
  } else if (handler_) {
    handler_->OnQuestion({next_id_++, asker, error, false});
  }
}

bool CertificateDecisions::IsAccepted(const Error& error) const {
  return !closed_ && lifetime_ == Lifetime::kSession && CanAccept(error) &&
         Covers(0, error.key, ErrorBits(error.status));
}

bool CertificateDecisions::Accept(uint64_t id) {
  const auto found = std::ranges::find(pending_, id, &Pending::id);
  if (!id || found == pending_.end()) {
    return false;
  }
  CHECK(CanAccept(found->error));
  auto pending = std::move(*found);
  pending_.erase(found);
  accepted_[{pending.scope, pending.error.key}] |=
      ErrorBits(pending.error.status);
  std::vector<Answered> answered;
  for (auto& waiter : pending.waiters) {
    // The answer that a new request would get, so that no rule is passed by
    // having waited.
    const bool accepted =
        Settled(waiter.asker, pending.error, waiter.errors) == true;
    answered.push_back({std::move(waiter.reply), accepted});
  }
  Advance();
  Run(std::move(answered));
  return true;
}

bool CertificateDecisions::Refuse(uint64_t id, bool rest_of_document) {
  const auto found = std::ranges::find(pending_, id, &Pending::id);
  if (!id || found == pending_.end()) {
    return false;
  }
  auto pending = std::move(*found);
  pending_.erase(found);
  // Others may wait for the same answer. Only the document that the app was told
  // about loses its later questions, also when it was stopped and no longer waits.
  if (const auto named = pending.asker.document) {
    refused_[named].insert(pending.error.key);
    if (rest_of_document) {
      refused_documents_.insert(named);
    }
  }
  std::vector<Answered> answered;
  for (auto& waiter : pending.waiters) {
    refused_[waiter.asker.document].insert(pending.error.key);
    answered.push_back({std::move(waiter.reply), false});
  }
  TakeOutRefused();
  Run(std::move(answered));
  return true;
}

void CertificateDecisions::ForgetSite(const std::string& host, uint16_t port) {
  std::erase_if(accepted_, [&](const auto& entry) {
    return entry.first.second.host == host && entry.first.second.port == port;
  });
}

void CertificateDecisions::RetireDocument(uint64_t document) {
  refused_.erase(document);
  refused_documents_.erase(document);
  replaced_documents_.erase(document);
  std::erase_if(shown_documents_,
                [&](const auto& entry) { return entry.second == document; });
  // An answer that still comes for it has nothing left to refuse.
  for (auto& pending : pending_) {
    if (pending.asker.document == document) {
      pending.asker.document = 0;
    }
  }
  if (lifetime_ == Lifetime::kDocument) {
    std::erase_if(accepted_, [&](const auto& entry) {
      return entry.first.first == document;
    });
  }
  Drop([&](const Asker& asker) { return asker.document == document; });
}

void CertificateDecisions::ShowDocument(uint64_t view, uint64_t document) {
  auto& shown = shown_documents_[view];
  if (shown == document) {
    return;
  }
  const uint64_t previous = std::exchange(shown, document);
  replaced_documents_.erase(document);
  if (previous) {
    replaced_documents_.insert(previous);
    // A new navigation that waits is a document of its own.
    Drop([&](const Asker& asker) {
      return asker.document == previous && !asker.main_frame;
    });
  }
}

void CertificateDecisions::StopView(uint64_t view) {
  Drop([&](const Asker& asker) { return asker.view == view; });
}

void CertificateDecisions::HoldView(uint64_t view) {
  held_views_.insert(view);
}

void CertificateDecisions::ReleaseView(uint64_t view) {
  if (!held_views_.erase(view)) {
    return;
  }
  std::vector<Report> told;
  std::erase_if(held_reports_, [&](Report& report) {
    if (report.asker.view != view) {
      return false;
    }
    told.push_back(std::move(report));
    return true;
  });
  for (const auto& report : told) {
    Tell(report.asker, report.error);
  }
  Advance();
}

void CertificateDecisions::CloseView(uint64_t view) {
  closed_views_.insert(view);
  held_views_.erase(view);
  shown_documents_.erase(view);
  Drop([&](const Asker& asker) { return asker.view == view; });
}

void CertificateDecisions::Close() {
  closed_ = true;
  accepted_.clear();
  Drop([](const Asker&) { return true; });
}

void CertificateDecisions::Drop(base::FunctionRef<bool(const Asker&)> gone) {
  std::erase_if(held_reports_,
                [&](const Report& report) { return gone(report.asker); });
  TakeOut([&](const Asker& asker, const Key&) { return gone(asker); });
}

void CertificateDecisions::TakeOutRefused() {
  TakeOut([&](const Asker& asker, const Key& key) {
    return Refused(asker, key);
  });
}

void CertificateDecisions::TakeOut(
    base::FunctionRef<bool(const Asker&, const Key&)> ended) {
  std::vector<Answered> answered;
  std::vector<uint64_t> withdrawn;
  for (auto& pending : pending_) {
    std::erase_if(pending.waiters, [&](Waiter& waiter) {
      if (!ended(waiter.asker, pending.error.key)) {
        return false;
      }
      answered.push_back({std::move(waiter.reply), false});
      return true;
    });
    if (pending.id && pending.waiters.empty()) {
      withdrawn.push_back(pending.id);
    }
  }
  std::erase_if(pending_, [](const Pending& pending) {
    return pending.waiters.empty();
  });
  for (const auto id : withdrawn) {
    if (handler_) {
      handler_->OnWithdrawn(id);
    }
  }
  Advance();
  Run(std::move(answered));
}

bool CertificateDecisions::Busy(uint64_t view) const {
  return std::ranges::any_of(pending_, [&](const Pending& pending) {
    return pending.id && pending.asker.view == view;
  });
}

void CertificateDecisions::Advance() {
  std::vector<Answered> answered;
  while (true) {
    // Earlier answers may have settled questions that nobody was asked yet.
    for (auto& pending : pending_) {
      if (pending.id) {
        continue;
      }
      std::erase_if(pending.waiters, [&](Waiter& waiter) {
        const auto settled =
            Settled(waiter.asker, pending.error, waiter.errors);
        if (settled) {
          answered.push_back({std::move(waiter.reply), *settled});
        }
        return settled.has_value();
      });
    }
    std::erase_if(pending_, [](const Pending& pending) {
      return pending.waiters.empty();
    });

    Pending* next = nullptr;
    const Waiter* asking = nullptr;
    for (auto& pending : pending_) {
      if (pending.id) {
        continue;
      }
      for (const auto& waiter : pending.waiters) {
        if (!held_views_.contains(waiter.asker.view) &&
            !Busy(waiter.asker.view) &&
            (!asking ||
             (waiter.asker.main_frame && !asking->asker.main_frame))) {
          next = &pending;
          asking = &waiter;
        }
      }
    }
    if (!next || !handler_) {
      break;
    }
    next->asker = asking->asker;
    next->id = next_id_++;
    // The handler may answer, and change everything here, before it returns.
    const Question question{next->id, next->asker, next->error, true};
    handler_->OnQuestion(question);
  }
  Run(std::move(answered));
}

// static
void CertificateDecisions::Run(std::vector<Answered> answered) {
  for (auto& entry : answered) {
    std::move(entry.reply).Run(entry.accepted);
  }
}

}  // namespace alloy::guest::certificates
