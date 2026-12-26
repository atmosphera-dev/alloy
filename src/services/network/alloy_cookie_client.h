// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef SERVICES_NETWORK_ALLOY_COOKIE_CLIENT_H_
#define SERVICES_NETWORK_ALLOY_COOKIE_CLIENT_H_

#include <string>
#include <vector>

#include "base/component_export.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/cookies/cookie_monster.h"
#include "services/network/public/cpp/session_cookie_delete_predicate.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom.h"

namespace network {

// Forwards the persistent store of the one cookie jar of an encrypted profile to
// the browser process. It holds no key, no file and no copy of a cookie.
//
// Cookies of a site whose setting is "session only" are never sent, so there is
// nothing to clean up when a session ends, whichever way it ends. Natively they are
// stored and deleted at an orderly shutdown.
class COMPONENT_EXPORT(NETWORK_SERVICE) AlloyCookieClient final
    : public net::CookieMonster::PersistentCookieStore {
 public:
  // Whether the cookies of this domain and scheme end with the session. Null when
  // no site has that setting.
  using SessionOnly = DeleteCookiePredicate;

  explicit AlloyCookieClient(mojo::PendingRemote<mojom::AlloyCookieStore> store);
  AlloyCookieClient(const AlloyCookieClient&) = delete;
  AlloyCookieClient& operator=(const AlloyCookieClient&) = delete;

  // The settings before any cookie is loaded. A stored cookie that they exclude is
  // deleted, and the jar never sees it.
  void SetSessionOnly(SessionOnly session_only);
  // The settings have changed. Cookies of `jar` that are excluded now are deleted
  // from the store and stay in the jar until the session ends. Those that are no
  // longer excluded are stored.
  void ChangeSessionOnly(SessionOnly session_only, net::CookieStore& jar);

  // net::CookieMonster::PersistentCookieStore:
  void Load(LoadedCallback loaded, const net::NetLogWithSource& net_log) override;
  void LoadCookiesForKey(const std::string& key, LoadedCallback loaded) override;
  void AddCookie(const net::CanonicalCookie& cookie) override;
  void UpdateCookieAccessTime(const net::CanonicalCookie& cookie) override;
  void DeleteCookie(const net::CanonicalCookie& cookie) override;
  void SetForceKeepSessionState() override;
  void SetBeforeCommitCallback(base::RepeatingClosure callback) override;
  // Also runs `done` when the browser side is gone: nothing can be saved then.
  void Flush(base::OnceClosure done) override;

 private:
  ~AlloyCookieClient() override;

  static bool Keeps(const SessionOnly& session_only, const net::CanonicalCookie& cookie);
  base::OnceCallback<void(const std::vector<net::CanonicalCookie>&)> Unpack(LoadedCallback loaded);
  void Reconcile(SessionOnly before, const std::vector<net::CanonicalCookie>& jar);

  SessionOnly session_only_;
  mojo::Remote<mojom::AlloyCookieStore> store_;
};

}  // namespace network
#endif  // SERVICES_NETWORK_ALLOY_COOKIE_CLIENT_H_
