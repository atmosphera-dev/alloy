// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/certificate_host.h"

#include <memory>
#include <utility>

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
                                 ViewOf view_of)
    : decisions_(lifetime), view_of_(std::move(view_of)) {
  Install(this);
}

CertificateHost::~CertificateHost() {
  Install(nullptr);
}

void CertificateHost::CloseView(uint64_t view) {
  decisions_.CloseView(view);
}

void CertificateHost::Close() {
  decisions_.Close();
}

void CertificateHost::Ask(const content::AlloyCertificateAsker& asker,
                          const content::AlloyCertificateError& error,
                          Reply reply) {
  decisions_.Ask({view_of_.Run(asker.contents), DocumentOf(asker.document),
                  asker.main_frame},
                 FromNative(error), std::move(reply));
}

bool CertificateHost::IsAccepted(const content::AlloyCertificateError& error) {
  return decisions_.IsAccepted(FromNative(error));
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
