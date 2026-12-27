<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Untrusted certificates in guests

A guest refuses every certificate it does not trust. With
`session->SetCertificateHandler(handler)` the app decides instead
(`include/alloy/alloy_guest_certificates.h`), for example to open a self-hosted
`https://nas.home`. Nothing else can accept one: not a stored exception, a
localhost switch, DevTools or a warning page.

Check `IsAvailable("certificates")` in PREPARED, or query
`ALLOY_CAPABILITY_GUEST_CERTIFICATES` through the [status API](status-api.md).

## Ask and answer

1. Set the handler while the session is ACTIVE, before `CreateView`. Requests
   made without a handler are refused.
2. `OnCertificateRequest` delivers an `AlloyGuestCertificateRequest`. Call
   `Accept()` or `Refuse(rest_of_document)` now, or keep the request and answer
   later. Alloy sets no time limit. A navigation stays pending and the old page
   stays usable; a resource stays pending in its page. [DevTools](guest-devtools.md)
   commands wait as long as a navigation does.
3. `OnCertificateRequestWithdrawn` says that nobody waits any more: the view
   navigated, stopped or closed, the page's renderer ended, another refusal
   covered it, or the session ended. Close the prompt.

An answer counts once. `Accept()` returns false after an answer or a withdrawal.
Dropping the last reference to an unanswered request refuses it. Setting NULL or
another handler refuses the open questions without a further callback, but keeps
what was accepted. There is no call that takes an accept back: close the session to
end it. (Stateless with `cut`, it ends with its document.)

A refusal counts at once for every request it covers, also for one that waits for a
question about another view. A later `Accept()` does not bring it back.

Callbacks run on the session's client sequence. The methods of a request are
thread-safe.

The app has at most one open question that names a view, the view's own navigation
first. Its other questions wait in the guest, so a page that invents hosts holds up
only itself; `Refuse(true)` ends it for that document. Requests with the same
certificate, host, port and address share one question, also across views; it names
the view that asked first. A popup's questions wait until the app has attached the
popup.

## What the app can check

| # | Method | Note |
|---:|---|---|
| 1 | `GetHost`, `GetPort`, `GetScheme` | The site of the request, from the browser process. `wss` for a WebSocket |
| 2 | `GetAddress` | The address of the connection that showed this certificate, taken from its TLS socket. **Empty if it is not known, as behind a proxy. Never treat that as a match** |
| 3 | `GetFingerprint`, `GetCertificate` | What the server sent. Compare the fingerprint with a stored one to notice an attacker who was in the network before the first visit |
| 4 | `GetError`, `GetCertStatus` | There can be more than one error, for example unknown issuer and expired |
| 5 | `IsMainFrame`, `GetTopLevelOrigin` | Whether the view itself goes there, or a page of another origin loads something from it. A page can also navigate its view, by a link or a redirect, so `IsMainFrame` alone does not mean that the app or the user chose the site |
| 6 | `GetViewId`, `GetDocumentId` | Who asked first. A document that is still loading has its ID already |

Everything in a request is hostile input: it comes from the guest and from a
server. Do not use a guest's answer for decisions elsewhere.

Compare scheme, host, port and address with what the user chose, not only one of
them. Name and address together keep a public name that was pointed to the home network,
or a home name that was pointed outside, from matching. Once a certificate is
accepted, every page in the session can reach that site, still subject to
Shields, the [Network Guard](guard-api.md) and Chromium's local network checks.

## What an accept covers

The key is the site's own certificate, host, port and address.

| # | Case | Result |
|---:|---|---|
| 1 | The same key, in any view of the session | Continues without a question |
| 2 | Another certificate, address or port, or an additional error | Asks again. The address is checked for every connection, also for one that is made between the answer and its use |
| 3 | The site shows a trusted certificate in between | What was accepted for that host and port is over |
| 4 | Refused | Stays refused for that document; a new navigation asks again |
| 5 | Requests of service and shared workers | Use what was accepted, otherwise refused without a question |
| 6 | Memory session, or stateless with `keep` | Lasts for the session, in the guest's memory only |
| 7 | Stateless with `cut` | Lasts for the document that asked. The next document asks again, and the app can answer from its own memory |

A host with an IPv4 and an IPv6 address, such as `localhost`, can ask twice.

## What nobody can accept

`CanAccept()` is false if the guest has already refused the request. The app
hears of it once per document, for example to explain the error.

| # | Reason |
|---:|---|
| 1 | HSTS or pinning protects the host |
| 2 | The certificate was revoked, or its pinned key is missing |
| 3 | The certificate belongs to a known interception |
| 4 | The certificate or its status is missing, or does not fit into one control message |

## When refused

`OnNavigationComplete` reports the certificate error, for example
`ERR_CERT_AUTHORITY_INVALID` (-202), and the view shows Chromium's plain error
page. It has no link, key sequence or script call that continues. A refused
resource fails like any network error. An `http:` address that the guest tried
over `https:` first falls back to `http:`.

Accepted certificates are never written to Chromium's stores, and Alloy logs
neither questions nor answers.

## Verification

Unit coverage is in `alloy_guest_certificate_unittests`,
`alloy_guest_certificate_client_unittests` and, for the address,
`alloy_certificate_address_unittests`. Two probes use self-signed servers and the
public SDK: `tools/guest_certificate_probe.py` proves the refusals without a
handler (`GUEST_CERTIFICATE_PASS`), `tools/guest_certificate_handler_probe.py`
the app's decisions (`GUEST_CERTIFICATE_HANDLER_PASS`). The
[standalone example](../tools/guest_test_support/sdk_examples/guest_certificates.cc)
builds against an unpacked SDK only.
