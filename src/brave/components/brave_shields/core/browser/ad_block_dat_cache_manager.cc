// Copyright (c) 2026 The Brave Authors. All rights reserved.
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this file,
// You can obtain one at https://mozilla.org/MPL/2.0/.

#include "brave/components/brave_shields/core/browser/ad_block_dat_cache_manager.h"
#include "base/alloy/storage_policy.h"

#include <optional>
#include <string_view>
#include <utility>

#include "base/check.h"
#include "base/check_op.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/important_file_writer.h"
#include "base/functional/bind.h"
#include "base/functional/callback.h"
#include "base/location.h"
#include "base/strings/string_view_util.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/task_traits.h"
#include "base/task/thread_pool.h"
#include "crypto/hash.h"

namespace brave_shields {
namespace {
constexpr char kAdblockCacheDir[] = "adblock_cache";
constexpr std::string_view kSnapshotMagic = "AlloyDATSnapshot1";

base::FilePath SnapshotPath(const base::FilePath& cache_dir, bool primary) {
  return cache_dir.AppendASCII(primary ? "engine0.snapshot"
                                       : "engine1.snapshot");
}

// Up to Alloy 0.3.5 this file was loaded without a look at the lists, and pages
// then waited forever. Nothing reads it any more, but an older Alloy would.
void DeleteUnboundCache(const base::FilePath& cache_dir, bool primary) {
  base::DeleteFile(
      cache_dir.AppendASCII(primary ? "engine0.dat" : "engine1.dat"));
}

std::optional<DATFileDataBuffer> ReadSnapshotFile(
    const base::FilePath& cache_dir, bool primary, std::string identity) {
  DeleteUnboundCache(cache_dir, primary);
  const auto file = base::ReadFileToBytes(SnapshotPath(cache_dir, primary));
  return file ? UnpackSnapshotFile(*file, identity) : std::nullopt;
}

void WriteSnapshotFile(const base::FilePath& cache_dir, bool primary,
                       std::string identity, DATFileDataBuffer dat,
                       std::shared_ptr<AdBlockLoadEpoch> epoch) {
  epoch->Publish([&] {
    DeleteUnboundCache(cache_dir, primary);
    if (!base::CreateDirectory(cache_dir)) return;
    const auto file = PackSnapshotFile(identity, dat);
    base::ImportantFileWriter::WriteFileAtomically(
        SnapshotPath(cache_dir, primary), base::as_string_view(file));
  });
}
}  // namespace

DATFileDataBuffer PackSnapshot(std::string_view identity,
                               base::span<const uint8_t> payload) {
  CHECK_EQ(identity.size(), kSnapshotIdentitySize);
  DATFileDataBuffer snapshot;
  // At once, so that no copy of private rules stays behind in a freed buffer.
  snapshot.reserve(kSnapshotMagic.size() + identity.size() + payload.size());
  snapshot.insert(snapshot.end(), kSnapshotMagic.begin(), kSnapshotMagic.end());
  snapshot.insert(snapshot.end(), identity.begin(), identity.end());
  snapshot.insert(snapshot.end(), payload.begin(), payload.end());
  return snapshot;
}

base::expected<base::span<const uint8_t>, SnapshotMismatch> UnpackSnapshot(
    base::span<const uint8_t> snapshot, std::string_view identity) {
  constexpr size_t kHeader = kSnapshotMagic.size() + kSnapshotIdentitySize;
  if (snapshot.size() < kHeader ||
      snapshot.first(kSnapshotMagic.size()) !=
          base::as_byte_span(kSnapshotMagic)) {
    return base::unexpected(SnapshotMismatch::kMalformed);
  }
  if (snapshot.subspan(kSnapshotMagic.size(), kSnapshotIdentitySize) !=
      base::as_byte_span(identity)) {
    return base::unexpected(SnapshotMismatch::kOtherIdentity);
  }
  return snapshot.subspan(kHeader);
}

DATFileDataBuffer PackSnapshotFile(std::string_view identity,
                                   base::span<const uint8_t> dat) {
  const auto sum = crypto::hash::Sha256(dat);
  DATFileDataBuffer payload(sum.begin(), sum.end());
  payload.insert(payload.end(), dat.begin(), dat.end());
  return PackSnapshot(identity, payload);
}

std::optional<DATFileDataBuffer> UnpackSnapshotFile(
    base::span<const uint8_t> file, std::string_view identity) {
  const auto payload = UnpackSnapshot(file, identity);
  if (!payload.has_value() || payload->size() < crypto::hash::kSha256Size) {
    return std::nullopt;
  }
  const auto [sum, dat] = payload->split_at(crypto::hash::kSha256Size);
  const auto actual = crypto::hash::Sha256(dat);
  if (sum != base::span(actual)) return std::nullopt;
  return DATFileDataBuffer(dat.begin(), dat.end());
}

AdBlockDATCacheManager::AdBlockDATCacheManager(const base::FilePath& profile_dir)
    : cache_dir_(profile_dir.AppendASCII(kAdblockCacheDir)),
      task_runner_(base::ThreadPool::CreateSequencedTaskRunner(
          {base::MayBlock(), base::TaskShutdownBehavior::SKIP_ON_SHUTDOWN})) {}
AdBlockDATCacheManager::AdBlockDATCacheManager(Backend backend)
    : backend_(std::move(backend)) {
  CHECK(backend_->read_snapshot && backend_->write_snapshot && backend_->drop);
}
AdBlockDATCacheManager::~AdBlockDATCacheManager() = default;
bool AdBlockDATCacheManager::ReadSnapshot(bool primary,std::string identity,SnapshotReply reply) {
  CHECK_EQ(identity.size(), kSnapshotIdentitySize);
  if (backend_) {
    return backend_->read_snapshot.Run(primary,std::move(identity),std::move(reply));
  }
  if (base::alloy::IsNoDiskProcess()) {
    return base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(std::move(reply), std::nullopt));
  }
  return task_runner_->PostTaskAndReplyWithResult(FROM_HERE,
      base::BindOnce(&ReadSnapshotFile, cache_dir_, primary, std::move(identity)),
      std::move(reply));
}
bool AdBlockDATCacheManager::WriteSnapshot(bool primary,std::string identity,
    DATFileDataBuffer dat,std::shared_ptr<AdBlockLoadEpoch> epoch) {
  CHECK_EQ(identity.size(), kSnapshotIdentitySize);
  CHECK(epoch);
  if (backend_) {
    return backend_->write_snapshot.Run(primary,std::move(identity),std::move(dat),std::move(epoch));
  }
  if (base::alloy::IsNoDiskProcess()) return false;
  return task_runner_->PostTask(FROM_HERE, base::BindOnce(&WriteSnapshotFile,
      cache_dir_, primary, std::move(identity), std::move(dat), std::move(epoch)));
}
bool AdBlockDATCacheManager::DropDATCache() {
  if (backend_) return backend_->drop.Run();
  if (base::alloy::IsNoDiskProcess()) return false;
  return task_runner_->PostTask(FROM_HERE, base::BindOnce(
      [](base::FilePath path) { base::DeletePathRecursively(path); }, cache_dir_));
}
}  // namespace brave_shields
