// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/alloy_record_stores.h"

#include "brave/alloy/site_records/native_profile_configuration.h"
#include "brave/alloy/site_records/record_capability.h"
#include "content/browser/storage_partition_impl.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/browser_thread.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"

namespace content {

scoped_refptr<alloy::site_records::RecordStores> GetAlloyRecordStores(
    StoragePartitionImpl& partition) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto* context = partition.browser_context();
  if (!context || !partition.GetConfig().is_default()) return nullptr;
  const auto* input = alloy::site_records::NativeProfileConfiguration::Get(*context);
  return input && input->admitted() ? alloy::site_records::GetRecordStores(*input) : nullptr;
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
