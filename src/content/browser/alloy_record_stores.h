// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_ALLOY_RECORD_STORES_H_
#define CONTENT_BROWSER_ALLOY_RECORD_STORES_H_

#include <optional>

#include "base/memory/scoped_refptr.h"
#include "brave/alloy/site_records/record_stores.h"
#include "content/common/content_export.h"
#include "url/origin.h"

#include "mojo/public/cpp/bindings/pending_remote.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom-forward.h"

namespace blink {
class StorageKey;
}

namespace content {
class StoragePartitionImpl;

// UI-only. The one way for cookies, DOM storage, quota and IndexedDB to reach
// encrypted site records. Null means the store stays in memory: memory-only and
// stateless contexts, contexts without an Alloy profile, partitions other than
// the default one, and a context that its profile has ended. It is not null when
// damage has closed the files of a live context: they refuse every open, while a
// store in memory would look like an empty one.
CONTENT_EXPORT scoped_refptr<alloy::site_records::RecordStores>
GetAlloyRecordStores(StoragePartitionImpl& partition);

// Whether this partition has records that nobody can read now, because the profile is
// locked or damage has closed its files. What they hold is not gone, so only this tells
// an empty record from a refused one. Once true it stays true.
CONTENT_EXPORT bool HasLockedAlloyRecords(StoragePartitionImpl& partition);

// The persistent store for the cookie jar of this partition's own network
// context, under the same conditions. Invalid means that cookies stay in memory.
// The contexts of embedded state never ask.
CONTENT_EXPORT mojo::PendingRemote<network::mojom::AlloyCookieStore> BindAlloyCookieStore(
    StoragePartitionImpl& partition);

// The principal of the record that keeps this key's data, or nullopt when the
// data must stay in memory. Only first-party keys are kept: embedded state has a
// nonce or another top-level site, and an A-B-A frame has a cross-site ancestor.
CONTENT_EXPORT std::optional<url::Origin> AlloyRecordOriginForStorageKey(
    const blink::StorageKey& key);

}  // namespace content
#endif  // CONTENT_BROWSER_ALLOY_RECORD_STORES_H_
