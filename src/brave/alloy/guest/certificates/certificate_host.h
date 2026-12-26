// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_HOST_H_
#define BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_HOST_H_

#include <cstdint>
#include <functional>
#include <string>

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "brave/alloy/guest/certificates/certificate_decisions.h"
#include "brave/alloy/guest/certificates/question_lane.h"
#include "content/public/browser/alloy_certificate_authority.h"

namespace alloy::guest::certificates {

// What a view reports about itself, so that no question outlives its reason.
struct ViewEvents {
  // The view shows another document, or none after its renderer ended.
  std::function<void(base::WeakPtr<base::SupportsUserData>)> document_shown;
  std::function<void()> stopped;
  std::function<void()> closed;
};

// The guest's authority: translates between Chromium's documents and the
// session's decisions, which the app makes through a QuestionLane. Without a
// handler of the app everything is refused.
class CertificateHost final : public content::AlloyCertificateAuthority {
 public:
  // The app's IDs of a view and of the document in it that asks.
  struct Page {
    uint64_t view = 0;
    uint64_t document = 0;
  };
  // The session's view that shows |contents|, or zeros.
  using PageOf =
      base::RepeatingCallback<Page(content::WebContents*, bool main_frame)>;

  CertificateHost(CertificateDecisions::Lifetime lifetime,
                  PageOf page_of,
                  QuestionLane::Send send);
  CertificateHost(const CertificateHost&) = delete;
  CertificateHost& operator=(const CertificateHost&) = delete;
  ~CertificateHost() override;

  // Runs one call of the app. False if it is malformed.
  bool Call(const std::string& operation, const std::string& payload);

  ViewEvents EventsOf(uint64_t view);
  // For a popup: its questions wait until the app has accepted it.
  void HoldView(uint64_t view);
  void ReleaseView(uint64_t view);
  // Refuses everything from now on.
  void Close();

  // content::AlloyCertificateAuthority:
  void Ask(const content::AlloyCertificateAsker& asker,
           const content::AlloyCertificateError& error,
           Reply reply) override;
  bool IsAccepted(const content::AlloyCertificateError& error) override;
  void OnTrustedResponse(const url::SchemeHostPort& site) override;

 private:
  class DocumentTag;
  // The ID of |document|, whose end ends its questions. Zero without one.
  uint64_t DocumentOf(const base::WeakPtr<base::SupportsUserData>& document);

  CertificateDecisions decisions_;
  QuestionLane lane_;
  const PageOf page_of_;
  uint64_t next_document_ = 1;
  base::WeakPtrFactory<CertificateHost> weak_factory_{this};
};

}  // namespace alloy::guest::certificates
#endif  // BRAVE_ALLOY_GUEST_CERTIFICATES_CERTIFICATE_HOST_H_
