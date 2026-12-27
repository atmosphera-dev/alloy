// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/certificate_host.h"

#include <memory>
#include <utility>

#include "url/scheme_host_port.h"

namespace alloy::guest::certificates {
namespace {
Error FromNative(const content::AlloyCertificateError& error) {
  return MakeError(error.url, error.net_error, error.ssl_info, error.fatal);
}
}  // namespace

// Moves from a navigation to its document with Chromium's own owner.
class CertificateHost::DocumentTag final : public base::SupportsUserData::Data {
 public:
  static inline const int kKey = 0;
  DocumentTag(base::WeakPtr<CertificateHost> host, uint64_t id)
      : host_(std::move(host)), id_(id) {}
  ~DocumentTag() override {
    if (host_) {
      host_->decisions_.RetireDocument(id_);
    }
  }
  uint64_t id() const { return id_; }

 private:
  const base::WeakPtr<CertificateHost> host_;
  const uint64_t id_;
};

CertificateHost::CertificateHost(CertificateDecisions::Lifetime lifetime,
                                 PageOf page_of,
                                 QuestionLane::Send send)
    : decisions_(lifetime),
      lane_(decisions_, std::move(send)),
      page_of_(std::move(page_of)) {
  Install(this);
}

CertificateHost::~CertificateHost() {
  Install(nullptr);
}

bool CertificateHost::Call(const std::string& operation,
                           const std::string& payload) {
  return lane_.Call(operation, payload);
}

ViewEvents CertificateHost::EventsOf(uint64_t view) {
  const auto host = weak_factory_.GetWeakPtr();
  return {
      .document_shown =
          [host, view](base::WeakPtr<base::SupportsUserData> document) {
            if (host) {
              host->decisions_.ShowDocument(view, host->DocumentOf(document));
            }
          },
      .stopped =
          [host, view] {
            if (host) {
              host->decisions_.StopView(view);
            }
          },
      .closed =
          [host, view] {
            if (host) {
              host->decisions_.CloseView(view);
            }
          },
  };
}

void CertificateHost::HoldView(uint64_t view) {
  decisions_.HoldView(view);
}

void CertificateHost::ReleaseView(uint64_t view) {
  decisions_.ReleaseView(view);
}

void CertificateHost::Close() {
  decisions_.Close();
}

void CertificateHost::Ask(const content::AlloyCertificateAsker& asker,
                          const content::AlloyCertificateError& error,
                          Reply reply) {
  const Page page = page_of_.Run(asker.contents, asker.main_frame);
  const Asker waiter{.view = page.view,
                     .document = DocumentOf(asker.document),
                     .main_frame = asker.main_frame,
                     .page = page.document,
                     .scheme = std::string(error.url.scheme()),
                     .top_level_origin = asker.top_level_origin};
  Error question = FromNative(error);
  if (!QuestionLane::Fits(waiter, question)) {
    question.complete = false;
    question.certificates.clear();
  }
  decisions_.Ask(waiter, question, std::move(reply));
}

bool CertificateHost::IsAccepted(const content::AlloyCertificateError& error) {
  return decisions_.IsAccepted(FromNative(error));
}

void CertificateHost::OnTrustedResponse(const url::SchemeHostPort& site) {
  decisions_.ForgetSite(std::string(site.host()), site.port());
}

uint64_t CertificateHost::DocumentOf(
    const base::WeakPtr<base::SupportsUserData>& document) {
  if (!document) {
    return 0;
  }
  auto* tag =
      static_cast<DocumentTag*>(document->GetUserData(&DocumentTag::kKey));
  if (!tag) {
    auto created = std::make_unique<DocumentTag>(weak_factory_.GetWeakPtr(),
                                                 next_document_++);
    tag = created.get();
    document->SetUserData(&DocumentTag::kKey, std::move(created));
  }
  return tag->id();
}

}  // namespace alloy::guest::certificates
