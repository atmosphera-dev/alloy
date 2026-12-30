// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_RECORD_COOKIE_STORE_H_
#define BRAVE_ALLOY_SITE_RECORDS_RECORD_COOKIE_STORE_H_

#include <stddef.h>

#include <string>
#include <string_view>
#include <vector>

#include "base/functional/callback_forward.h"
#include "base/memory/ref_counted.h"
#include "base/memory/scoped_refptr.h"
#include "base/threading/sequence_bound.h"
#include "brave/alloy/site_records/record_stores.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "net/cookies/canonical_cookie.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom-forward.h"

namespace alloy::site_records {

class NativeProfileConfiguration;

// The domain of the record that keeps this cookie, or empty when the cookie must
// stay in memory: a session cookie, a cookie without a site record, and one that
// belongs to embedded state (partitioned to another site, below a cross-site
// ancestor, or with a nonce).
std::string RecordDomainForCookie(const net::CanonicalCookie& cookie);

struct CookieCounts {
  int stored = 0;   // The record keeps them.
  int session = 0;  // In memory only: without an expiry time.
};
// The cookies of this record's site. Those that other sites hold for it are theirs.
CookieCounts CountCookies(const std::vector<net::CanonicalCookie>& cookies, std::string_view domain);

// The persistent cookies of one unlocked profile generation. Each site record has
// its own native cookie database; the network process sees one store. A change is
// saved about a second later, together with those of all other sites.
class RecordCookieStore final : public base::RefCountedThreadSafe<RecordCookieStore> {
 public:
  // A site that was used lately keeps its database open.
  static constexpr size_t kIdleStores = 8;
  static constexpr base::TimeDelta kSaveDelay = base::Seconds(1);

  explicit RecordCookieStore(scoped_refptr<RecordStores> stores);
  RecordCookieStore(const RecordCookieStore&) = delete;
  RecordCookieStore& operator=(const RecordCookieStore&) = delete;

  // A pipe for the cookie jar of a new network context. Pipes are served one
  // after another: after a crash of the network process, or when a context is
  // created while the previous one closes, the next jar loads only what is saved
  // once the last message of the previous one has been handled. The remote is
  // invalid when the profile is closing.
  mojo::PendingRemote<network::mojom::AlloyCookieStore> Bind();

  // A jar that hears nothing of a site takes it for one without cookies, and all other
  // sites wait for its first load. So the cookies of a damaged site are held back, and
  // only once every request to it is refused is the jar told that it has none. `done`
  // runs after that, on the sequence of the caller.
  void LeaveOut(const std::string& domain, base::OnceClosure done);
  // The record of this site is gone. A new one is a site like any other.
  void Readmit(const std::string& domain);

 private:
  friend class base::RefCountedThreadSafe<RecordCookieStore>;
  class Jar;
  ~RecordCookieStore();

  const scoped_refptr<RecordStores> stores_;
  base::SequenceBound<Jar> jar_;
};

// Attached by the profile owner before native construction. The getter returns
// null for every context that is not backed by an encrypted profile.
void SetRecordCookieStore(NativeProfileConfiguration& configuration,
                          scoped_refptr<RecordCookieStore> cookies);
scoped_refptr<RecordCookieStore> GetRecordCookieStore(
    const NativeProfileConfiguration& configuration);

}  // namespace alloy::site_records
#endif  // BRAVE_ALLOY_SITE_RECORDS_RECORD_COOKIE_STORE_H_
