// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_GUEST_CERTIFICATES_H_
#define ALLOY_INCLUDE_ALLOY_GUEST_CERTIFICATES_H_
#pragma once
#include "include/cef_base.h"
#include "include/cef_values.h"
#if CEF_API_ADDED(CEF_EXPERIMENTAL)
class AlloyGuestSession;

///
/// EXPERIMENTAL: One question about a certificate that a guest session does not
/// trust. Everything here comes from the guest and from the server it reached:
/// treat it as hostile input. Methods are thread-safe. Dropping the last
/// reference to an unanswered request refuses it.
///
/*--cef(source=library,added=experimental)--*/
class AlloyGuestCertificateRequest : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return this session's ID for the question. IDs only rise.
  ///
  /*--cef()--*/
  virtual uint64_t GetId() = 0;
  ///
  /// Return the ID of the view that asked first. Other views can wait for the
  /// same answer.
  ///
  /*--cef()--*/
  virtual uint64_t GetViewId() = 0;
  ///
  /// Return the ID of the document in that view: the page that needs a
  /// resource, or the one that the navigation will load.
  ///
  /*--cef()--*/
  virtual uint64_t GetDocumentId() = 0;
  ///
  /// True for a navigation of the view itself, also one that its page or a
  /// redirect started. False for a frame, resource, worker or WebSocket of its
  /// page.
  ///
  /*--cef()--*/
  virtual bool IsMainFrame() = 0;
  ///
  /// Return the origin of the page in the view, "null" for an opaque one. Empty
  /// for a navigation of the view itself.
  ///
  /*--cef()--*/
  virtual CefString GetTopLevelOrigin() = 0;
  ///
  /// Return "https" or "wss".
  ///
  /*--cef()--*/
  virtual CefString GetScheme() = 0;
  ///
  /// Return the canonical host as in a URL: lower case, IPv6 in brackets.
  ///
  /*--cef()--*/
  virtual CefString GetHost() = 0;
  ///
  /// Return the port, also if it is the scheme's default one.
  ///
  /*--cef()--*/
  virtual int GetPort() = 0;
  ///
  /// Return the IP literal of the connection that showed this certificate,
  /// without brackets. Empty if it is not known, as behind a proxy: never treat
  /// that as a match.
  ///
  /*--cef()--*/
  virtual CefString GetAddress() = 0;
  ///
  /// Return the network error, one of ERR_CERT_* for a certificate that can be
  /// accepted.
  ///
  /*--cef()--*/
  virtual int GetError() = 0;
  ///
  /// Return all cef_cert_status_t bits. There can be more than one error.
  ///
  /*--cef()--*/
  virtual uint32_t GetCertStatus() = 0;
  ///
  /// Return the number of certificates the server sent. Zero only if CanAccept
  /// is false.
  ///
  /*--cef()--*/
  virtual size_t GetCertificateCount() = 0;
  ///
  /// Return one certificate as sent by the server, in DER. The site's own one
  /// has |index| zero. NULL if there is none at |index|.
  ///
  /*--cef()--*/
  virtual CefRefPtr<CefBinaryValue> GetCertificate(size_t index) = 0;
  ///
  /// Return the SHA-256 of the site's own certificate in lower case hex. It is
  /// computed in the app. Empty without a certificate.
  ///
  /*--cef()--*/
  virtual CefString GetFingerprint() = 0;
  ///
  /// False if nobody may accept this error: HSTS or pinning protects the site,
  /// the certificate was revoked or belongs to a known interception, or it could
  /// not be reported in full. The guest has then already refused.
  ///
  /*--cef()--*/
  virtual bool CanAccept() = 0;
  ///
  /// Accept this certificate for this host, port and address, for the whole
  /// session. In a stateless session with "cut" it counts for the asking
  /// document only. True means queued. False if the request was answered or
  /// withdrawn, or can't be accepted.
  ///
  /*--cef()--*/
  virtual bool Accept() = 0;
  ///
  /// Refuse this certificate until the document is replaced. If
  /// |rest_of_document| is true, also refuse everything else this document
  /// waits for or asks later. A refused request stays refused, whatever the
  /// answer to another question is. No effect after an answer or a withdrawal.
  ///
  /*--cef()--*/
  virtual void Refuse(bool rest_of_document) = 0;
};

///
/// EXPERIMENTAL: Decides about untrusted certificates of one guest session.
/// Callbacks run on the session's serialized client sequence and may reenter.
///
/*--cef(source=client,added=experimental)--*/
class AlloyGuestCertificateHandler : public virtual CefBaseRefCounted {
 public:
  ///
  /// The guest does not trust a certificate. Answer now, or keep |request| and
  /// answer later: Alloy sets no time limit, and the page waits. At most one
  /// open question names the same view.
  ///
  /*--cef()--*/
  virtual void OnCertificateRequest(
      CefRefPtr<AlloyGuestSession> session,
      CefRefPtr<AlloyGuestCertificateRequest> request) = 0;
  ///
  /// Nobody waits for an answer to |request_id| any more, because the view
  /// navigated, stopped or closed, another refusal covered it, or the session
  /// ended. Close the prompt.
  ///
  /*--cef()--*/
  virtual void OnCertificateRequestWithdrawn(
      CefRefPtr<AlloyGuestSession> session,
      uint64_t request_id) = 0;
};
#endif
#endif  // ALLOY_INCLUDE_ALLOY_GUEST_CERTIFICATES_H_
