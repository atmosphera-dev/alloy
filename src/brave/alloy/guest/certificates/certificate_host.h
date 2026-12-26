// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_HOST_H_
#define BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_HOST_H_

#include <cstdint>

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "brave/alloy/guest/certificates/certificate_decisions.h"
#include "content/public/browser/alloy_certificate_authority.h"

namespace alloy::guest::certificates {

// The guest's authority: translates between Chromium's documents and the
// session's decisions. No app can be asked yet, so it refuses everything.
class CertificateHost final : public content::AlloyCertificateAuthority {
 public:
  // The session's view that shows |contents|, or zero.
  using ViewOf = base::RepeatingCallback<uint64_t(content::WebContents*)>;

  CertificateHost(CertificateDecisions::Lifetime lifetime, ViewOf view_of);
  CertificateHost(const CertificateHost&) = delete;
  CertificateHost& operator=(const CertificateHost&) = delete;
  ~CertificateHost() override;

  void CloseView(uint64_t view);
  // Refuses everything from now on.
  void Close();

  // content::AlloyCertificateAuthority:
  void Ask(const content::AlloyCertificateAsker& asker,
           const content::AlloyCertificateError& error,
           Reply reply) override;
  bool IsAccepted(const content::AlloyCertificateError& error) override;

 private:
  class DocumentTag;
  // The ID of |document|, whose end ends its questions. Zero without one.
  uint64_t DocumentOf(const base::WeakPtr<base::SupportsUserData>& document);

  CertificateDecisions decisions_;
  const ViewOf view_of_;
  uint64_t next_document_ = 1;
  base::WeakPtrFactory<CertificateHost> weak_factory_{this};
};

}  // namespace alloy::guest::certificates
#endif  // BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_HOST_H_
