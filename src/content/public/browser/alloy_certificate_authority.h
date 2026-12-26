// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_PUBLIC_BROWSER_ALLOY_CERTIFICATE_AUTHORITY_H_
#define CONTENT_PUBLIC_BROWSER_ALLOY_CERTIFICATE_AUTHORITY_H_

#include <string>

#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/supports_user_data.h"
#include "content/common/content_export.h"
#include "net/ssl/ssl_info.h"
#include "url/gurl.h"

namespace url {
class SchemeHostPort;
}

namespace content {
class WebContents;

// A certificate error as the network service reported it.
struct CONTENT_EXPORT AlloyCertificateError {
  AlloyCertificateError();
  AlloyCertificateError(const AlloyCertificateError&);
  ~AlloyCertificateError();

  GURL url;
  int net_error = 0;
  net::SSLInfo ssl_info;
  bool fatal = false;
};

// The document that waits for the answer.
struct CONTENT_EXPORT AlloyCertificateAsker {
  AlloyCertificateAsker();
  AlloyCertificateAsker(const AlloyCertificateAsker&);
  ~AlloyCertificateAsker();

  raw_ptr<WebContents> contents = nullptr;
  // The top-level document, or the navigation that will become it.
  base::WeakPtr<base::SupportsUserData> document;
  bool main_frame = false;
  // The page in the view that needs the request. Empty for a main frame.
  std::string top_level_origin;
};

// Decides about untrusted certificates in a guest session. A guest's browser
// process asks nobody else: not Chromium's stored exceptions, its localhost
// switch, DevTools or CEF. Whatever goes wrong, the answer is a refusal.
class CONTENT_EXPORT AlloyCertificateAuthority {
 public:
  using Reply = base::OnceCallback<void(bool accepted)>;

  // True in a guest's browser process, with or without an installed authority.
  static bool Decides();
  // The owner clears it with null before it goes away.
  static void Install(AlloyCertificateAuthority* authority);

  // Answers exactly once, also if the authority drops |reply|.
  static void AskInstalled(const AlloyCertificateAsker& asker,
                           const AlloyCertificateError& error,
                           Reply reply);
  // For requests of workers, which have no document to ask for.
  static bool AcceptedByInstalled(const AlloyCertificateError& error);
  // |site| answered over a connection with a certificate that is trusted.
  static void TrustedResponse(const url::SchemeHostPort& site);

  virtual void Ask(const AlloyCertificateAsker& asker,
                   const AlloyCertificateError& error,
                   Reply reply) = 0;
  virtual bool IsAccepted(const AlloyCertificateError& error) = 0;
  virtual void OnTrustedResponse(const url::SchemeHostPort& site) = 0;

 protected:
  virtual ~AlloyCertificateAuthority() = default;
};

}  // namespace content
#endif  // CONTENT_PUBLIC_BROWSER_ALLOY_CERTIFICATE_AUTHORITY_H_
