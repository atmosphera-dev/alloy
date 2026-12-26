// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "services/network/alloy_cookie_client.h"

#include <memory>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/task/sequenced_task_runner.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "net/cookies/canonical_cookie.h"

namespace network {

AlloyCookieClient::AlloyCookieClient(mojo::PendingRemote<mojom::AlloyCookieStore> store)
    : store_(std::move(store)) {}
AlloyCookieClient::~AlloyCookieClient() { Send(); }

void AlloyCookieClient::Change(Operation operation, const net::CanonicalCookie& cookie) {
  changes_.emplace_back(operation, cookie);
  if (changes_.size() == 1)
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&AlloyCookieClient::Send, weak_factory_.GetWeakPtr()));
}

void AlloyCookieClient::Send() {
  for (const auto& [operation, cookie] : net::AlloyCookieEndState(std::exchange(changes_, {}))) {
    switch (operation) {
      case Operation::kAdd: store_->Add(cookie); break;
      case Operation::kUpdateAccessTime: store_->UpdateAccessTime(cookie); break;
      case Operation::kDelete: store_->Delete(cookie); break;
    }
  }
}

bool AlloyCookieClient::Keeps(const SessionOnly& session_only, const net::CanonicalCookie& cookie) {
  // Natively only the attribute counts. A setting for https also covers a cookie
  // that https set without it.
  return !session_only ||
      !(session_only.Run(cookie.Domain(), cookie.SecureAttribute() ? net::CookieSourceScheme::kSecure
                                                                   : net::CookieSourceScheme::kNonSecure) ||
        session_only.Run(cookie.Domain(), cookie.SourceScheme()));
}

void AlloyCookieClient::SetSessionOnly(SessionOnly session_only) {
  session_only_ = std::move(session_only);
}

void AlloyCookieClient::ChangeSessionOnly(SessionOnly session_only, net::CookieStore& jar) {
  auto before = std::exchange(session_only_, std::move(session_only));
  if (!before && !session_only_) return;
  jar.GetAllCookiesAsync(base::BindOnce(
      [](scoped_refptr<AlloyCookieClient> self, SessionOnly before,
         const std::vector<net::CanonicalCookie>& cookies) {
        self->Reconcile(std::move(before), cookies);
      }, base::WrapRefCounted(this), std::move(before)));
}

void AlloyCookieClient::Reconcile(SessionOnly before, const std::vector<net::CanonicalCookie>& jar) {
  for (const auto& cookie : jar) {
    if (!cookie.IsPersistent()) continue;
    const bool kept = Keeps(before, cookie), keeps = Keeps(session_only_, cookie);
    if (kept && !keeps) Change(Operation::kDelete, cookie);
    if (!kept && keeps) Change(Operation::kAdd, cookie);
  }
}

base::OnceCallback<void(const std::vector<net::CanonicalCookie>&)> AlloyCookieClient::Unpack(
    LoadedCallback loaded) {
  // A reply never outlives `store_`. A reference would keep the pipe open for as
  // long as a load has no answer.
  return base::BindOnce([](AlloyCookieClient* self, LoadedCallback loaded,
                           const std::vector<net::CanonicalCookie>& cookies) {
    std::vector<std::unique_ptr<net::CanonicalCookie>> owned;
    owned.reserve(cookies.size());
    for (const auto& cookie : cookies) {
      if (Keeps(self->session_only_, cookie))
        owned.push_back(std::make_unique<net::CanonicalCookie>(cookie));
      else self->Change(Operation::kDelete, cookie);
    }
    std::move(loaded).Run(std::move(owned));
  }, base::Unretained(this), std::move(loaded));
}

// A load without an answer leaves the jar waiting, as it must: only the browser
// can say that a site has no cookies.
void AlloyCookieClient::Load(LoadedCallback loaded, const net::NetLogWithSource&) {
  Send();
  store_->Load(Unpack(std::move(loaded)));
}
void AlloyCookieClient::LoadCookiesForKey(const std::string& key, LoadedCallback loaded) {
  Send();
  store_->LoadForKey(key, Unpack(std::move(loaded)));
}
void AlloyCookieClient::AddCookie(const net::CanonicalCookie& cookie) {
  if (Keeps(session_only_, cookie)) Change(Operation::kAdd, cookie);
}
void AlloyCookieClient::UpdateCookieAccessTime(const net::CanonicalCookie& cookie) {
  if (Keeps(session_only_, cookie)) Change(Operation::kUpdateAccessTime, cookie);
}
void AlloyCookieClient::DeleteCookie(const net::CanonicalCookie& cookie) {
  Change(Operation::kDelete, cookie);
}
void AlloyCookieClient::SetForceKeepSessionState() {}
void AlloyCookieClient::SetBeforeCommitCallback(base::RepeatingClosure) {}
void AlloyCookieClient::Flush(base::OnceClosure done) {
  Send();
  store_->Flush(mojo::WrapCallbackWithDefaultInvokeIfNotRun(
      done ? std::move(done) : base::DoNothing()));
}

}  // namespace network
