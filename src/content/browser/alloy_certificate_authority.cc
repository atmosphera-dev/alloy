// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/public/browser/alloy_certificate_authority.h"

#include <utility>

#include "base/check.h"
#include "base/process/alloy_guest_runtime.h"
#include "content/public/browser/browser_thread.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"

namespace content {
namespace {
AlloyCertificateAuthority* g_authority = nullptr;
}  // namespace

AlloyCertificateError::AlloyCertificateError() = default;
AlloyCertificateError::AlloyCertificateError(const AlloyCertificateError&) =
    default;
AlloyCertificateError::~AlloyCertificateError() = default;

AlloyCertificateAsker::AlloyCertificateAsker() = default;
AlloyCertificateAsker::AlloyCertificateAsker(const AlloyCertificateAsker&) =
    default;
AlloyCertificateAsker::~AlloyCertificateAsker() = default;

// static
bool AlloyCertificateAuthority::Decides() {
  return alloy_guest_is_runtime();
}

// static
void AlloyCertificateAuthority::Install(AlloyCertificateAuthority* authority) {
  CHECK(!authority || !g_authority);
  g_authority = authority;
}

// static
void AlloyCertificateAuthority::AskInstalled(const AlloyCertificateAsker& asker,
                                             const AlloyCertificateError& error,
                                             Reply reply) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto answered =
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(std::move(reply), false);
  if (g_authority) {
    g_authority->Ask(asker, error, std::move(answered));
  }
}

// static
bool AlloyCertificateAuthority::AcceptedByInstalled(
    const AlloyCertificateError& error) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  return g_authority && g_authority->IsAccepted(error);
}

// static
void AlloyCertificateAuthority::TrustedResponse(
    const url::SchemeHostPort& site) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  if (g_authority) {
    g_authority->OnTrustedResponse(site);
  }
}

}  // namespace content
