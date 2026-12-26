// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "services/network/alloy_cookie_client.h"

#include <memory>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "net/cookies/canonical_cookie.h"

namespace network {
namespace {

using LoadedCallback = net::CookieMonster::PersistentCookieStore::LoadedCallback;

base::OnceCallback<void(const std::vector<net::CanonicalCookie>&)> Unpack(LoadedCallback loaded) {
  return base::BindOnce([](LoadedCallback loaded, const std::vector<net::CanonicalCookie>& cookies) {
    std::vector<std::unique_ptr<net::CanonicalCookie>> owned;
    owned.reserve(cookies.size());
    for (const auto& cookie : cookies)
      owned.push_back(std::make_unique<net::CanonicalCookie>(cookie));
    std::move(loaded).Run(std::move(owned));
  }, std::move(loaded));
}

}  // namespace

AlloyCookieClient::AlloyCookieClient(mojo::PendingRemote<mojom::AlloyCookieStore> store)
    : store_(std::move(store)) {}
AlloyCookieClient::~AlloyCookieClient() = default;

// A load without an answer leaves the jar waiting, as it must: only the browser
// can say that a site has no cookies.
void AlloyCookieClient::Load(LoadedCallback loaded, const net::NetLogWithSource&) {
  store_->Load(Unpack(std::move(loaded)));
}
void AlloyCookieClient::LoadCookiesForKey(const std::string& key, LoadedCallback loaded) {
  store_->LoadForKey(key, Unpack(std::move(loaded)));
}
void AlloyCookieClient::AddCookie(const net::CanonicalCookie& cookie) {
  store_->Add(cookie);
}
void AlloyCookieClient::UpdateCookieAccessTime(const net::CanonicalCookie& cookie) {
  store_->UpdateAccessTime(cookie);
}
void AlloyCookieClient::DeleteCookie(const net::CanonicalCookie& cookie) {
  store_->Delete(cookie);
}
void AlloyCookieClient::SetForceKeepSessionState() {}
void AlloyCookieClient::SetBeforeCommitCallback(base::RepeatingClosure) {}
void AlloyCookieClient::Flush(base::OnceClosure done) {
  store_->Flush(mojo::WrapCallbackWithDefaultInvokeIfNotRun(
      done ? std::move(done) : base::DoNothing()));
}

}  // namespace network
