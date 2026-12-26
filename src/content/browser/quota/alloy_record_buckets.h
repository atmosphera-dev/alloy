// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_QUOTA_ALLOY_RECORD_BUCKETS_H_
#define CONTENT_BROWSER_QUOTA_ALLOY_RECORD_BUCKETS_H_

#include <memory>

#include "base/memory/scoped_refptr.h"
#include "content/common/content_export.h"
#include "storage/browser/quota/alloy_bucket_records.h"
#include "storage/browser/quota/quota_settings.h"
#include "storage/browser/quota/special_storage_policy.h"

namespace alloy::site_records {
class RecordStores;
}

namespace content {
class StoragePartitionImpl;

// Keeps the buckets of each site in the `buckets` file of that site's record, so
// there is no list of sites outside the records. Sites that `policy` lets store
// data only for the session are left out. It may be null.
CONTENT_EXPORT std::unique_ptr<storage::AlloyBucketRecords>
MakeAlloyRecordBuckets(scoped_refptr<alloy::site_records::RecordStores> stores,
                       scoped_refptr<storage::SpecialStoragePolicy> policy);

// Null for every partition whose buckets stay in memory.
CONTENT_EXPORT std::unique_ptr<storage::AlloyBucketRecords>
CreateAlloyRecordBuckets(StoragePartitionImpl& partition);

// The limits of a partition that keeps buckets in records: Chromium's limits for
// a context without files of its own, a share of the memory for all sites and a
// third of that for one. Part of its stores is still in memory.
CONTENT_EXPORT void GetAlloyRecordQuotaSettings(
    storage::OptionalQuotaSettingsCallback callback);

}  // namespace content
#endif  // CONTENT_BROWSER_QUOTA_ALLOY_RECORD_BUCKETS_H_
