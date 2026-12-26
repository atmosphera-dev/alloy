// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_RECORD_COOKIE_STORE_H_
#define BRAVE_ALLOY_SITE_RECORDS_RECORD_COOKIE_STORE_H_

#include <stddef.h>

#include <string>
#include <utility>
#include <vector>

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

// Changes that are not saved yet, in order.
enum class CookieOperation { kAdd, kUpdateAccessTime, kDelete };
using CookieChanges = std::vector<std::pair<CookieOperation, net::CanonicalCookie>>;
// Adds a change behind the first `fixed` ones, in place of those that it makes
// meaningless. Only the last state of a cookie counts, so the list does not grow with
// the number of writes. Whoever writes the list has to put a removal before each add:
// the one that a page sent can be gone.
void KeepLastState(CookieChanges& changes, size_t fixed, CookieOperation operation,
                   const net::CanonicalCookie& cookie);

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
