// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef SERVICES_NETWORK_ALLOY_COOKIE_CLIENT_H_
#define SERVICES_NETWORK_ALLOY_COOKIE_CLIENT_H_

#include <string>

#include "base/component_export.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/cookies/cookie_monster.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom.h"

namespace network {

// Forwards the persistent store of the one cookie jar of an encrypted profile to
// the browser process. It holds no key, no file and no copy of a cookie.
class COMPONENT_EXPORT(NETWORK_SERVICE) AlloyCookieClient final
    : public net::CookieMonster::PersistentCookieStore {
 public:
  explicit AlloyCookieClient(mojo::PendingRemote<mojom::AlloyCookieStore> store);
  AlloyCookieClient(const AlloyCookieClient&) = delete;
  AlloyCookieClient& operator=(const AlloyCookieClient&) = delete;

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

  mojo::Remote<mojom::AlloyCookieStore> store_;
};

}  // namespace network
#endif  // SERVICES_NETWORK_ALLOY_COOKIE_CLIENT_H_
