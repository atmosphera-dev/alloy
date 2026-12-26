// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/alloy_record_stores.h"

#include "brave/alloy/site_records/native_profile_configuration.h"
#include "brave/alloy/site_records/record_capability.h"
#include "brave/alloy/site_records/record_cookie_store.h"
#include "content/browser/storage_partition_impl.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/browser_thread.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"

namespace content {
namespace {

using alloy::site_records::NativeProfileConfiguration;

// The profile behind this partition, locked or not.
const NativeProfileConfiguration* AnyProfile(StoragePartitionImpl& partition) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* context = partition.browser_context();
  if (!context || !partition.GetConfig().is_default()) return nullptr;
  return NativeProfileConfiguration::Get(*context);
}

// The encrypted profile behind this partition, or null when its data stays in
// memory.
const NativeProfileConfiguration* RecordProfile(StoragePartitionImpl& partition) {
  const auto* input = AnyProfile(partition);
  return input && input->admitted() ? input : nullptr;
}

}  // namespace

scoped_refptr<alloy::site_records::RecordStores> GetAlloyRecordStores(
    StoragePartitionImpl& partition) {
  const auto* profile = RecordProfile(partition);
  return profile ? alloy::site_records::GetRecordStores(*profile) : nullptr;
}

bool HasLockedAlloyRecords(StoragePartitionImpl& partition) {
  const auto* profile = AnyProfile(partition);
  return profile && (!profile->admitted() || !profile->files_open()) &&
         alloy::site_records::GetRecordStores(*profile);
}

mojo::PendingRemote<network::mojom::AlloyCookieStore> BindAlloyCookieStore(
    StoragePartitionImpl& partition) {
  const auto* profile = RecordProfile(partition);
  auto cookies = profile ? alloy::site_records::GetRecordCookieStore(*profile) : nullptr;
  return cookies ? cookies->Bind() : mojo::PendingRemote<network::mojom::AlloyCookieStore>();
}

std::optional<url::Origin> AlloyRecordOriginForStorageKey(const blink::StorageKey& key) {
  const auto& origin = key.origin();
  if (key.nonce() || !key.IsFirstPartyContext() ||
      alloy::site_records::RecordDomainForPrincipal(origin.GetURL(), origin).empty()) {
    return std::nullopt;
  }
  return origin;
}

}  // namespace content
