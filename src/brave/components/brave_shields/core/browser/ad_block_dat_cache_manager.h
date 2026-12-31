// Copyright (c) 2026 The Brave Authors. All rights reserved.
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this file,
// You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef BRAVE_COMPONENTS_BRAVE_SHIELDS_CORE_BROWSER_AD_BLOCK_DAT_CACHE_MANAGER_H_
#define BRAVE_COMPONENTS_BRAVE_SHIELDS_CORE_BROWSER_AD_BLOCK_DAT_CACHE_MANAGER_H_

#include <optional>
#include <memory>
#include <string>
#include <string_view>

#include "base/containers/span.h"
#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/memory/scoped_refptr.h"
#include "base/task/sequenced_task_runner.h"
#include "base/types/expected.h"
#include "brave/components/brave_component_updater/browser/dat_file_util.h"
#include "brave/components/brave_shields/core/browser/ad_block_load_epoch.h"

using brave_component_updater::DATFileDataBuffer;

namespace brave_shields {

// A compiled engine together with the identity of what it was made from: 32
// bytes for the configuration and 32 for the lists.
inline constexpr size_t kSnapshotIdentitySize = 64;
enum class SnapshotMismatch { kMalformed, kOtherIdentity };
DATFileDataBuffer PackSnapshot(std::string_view identity,
                               base::span<const uint8_t> payload);
// The payload, which is a part of |snapshot|.
base::expected<base::span<const uint8_t>, SnapshotMismatch> UnpackSnapshot(
    base::span<const uint8_t> snapshot, std::string_view identity);

// Nothing authenticates a file of a profile without a password. So its payload
// begins with the SHA-256 of the engine's bytes.
DATFileDataBuffer PackSnapshotFile(std::string_view identity,
                                   base::span<const uint8_t> dat);
std::optional<DATFileDataBuffer> UnpackSnapshotFile(
    base::span<const uint8_t> file, std::string_view identity);

// A profile owner can supply its admitted storage without exposing paths or
// keys. The supplied backend owns error reporting; an authentication/I/O error
// must never invoke SnapshotReply with a fabricated cache miss. Without a
// backend the files are below |profile_dir|, and whatever is wrong with them is
// a miss: the lists are compiled and the file is written anew.
class AdBlockDATCacheManager {
 public:
  using SnapshotReply = base::OnceCallback<void(std::optional<DATFileDataBuffer>)>;
  struct Backend {
    base::RepeatingCallback<bool()> drop;
    base::RepeatingCallback<bool(bool,std::string,SnapshotReply)> read_snapshot;
    base::RepeatingCallback<bool(bool,std::string,DATFileDataBuffer,std::shared_ptr<AdBlockLoadEpoch>)> write_snapshot;
  };
  explicit AdBlockDATCacheManager(const base::FilePath& profile_dir);
  explicit AdBlockDATCacheManager(Backend backend);
  ~AdBlockDATCacheManager();
  AdBlockDATCacheManager(const AdBlockDATCacheManager&) = delete;
  AdBlockDATCacheManager& operator=(const AdBlockDATCacheManager&) = delete;

  // False explicitly refuses scheduling. Accepted asynchronous storage errors
  // still go to the supplied backend's error owner, never to a cache miss.
  bool DropDATCache();
  bool ReadSnapshot(bool primary,std::string identity,SnapshotReply reply);
  bool WriteSnapshot(bool primary,std::string identity,DATFileDataBuffer dat,
      std::shared_ptr<AdBlockLoadEpoch> epoch);

 private:
  base::FilePath cache_dir_;
  scoped_refptr<base::SequencedTaskRunner> task_runner_;
  std::optional<Backend> backend_;
};

}  // namespace brave_shields
#endif
