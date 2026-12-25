// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/encrypted_profile.h"

#include <utility>
#include <condition_variable>
#include <algorithm>
#include <chrono>
#include <optional>

namespace alloy::site_records {
namespace {
constexpr size_t kDescriptorSize = 56;
constexpr size_t kEnvelopeSize = 80;
// Between two records, so that background cleanup never delays a page for long.
constexpr auto kCleanupPause = std::chrono::milliseconds(100);

FileStatus ParseBootstrap(base::span<const uint8_t> bootstrap,
                           KeySourceParameters* parameters) {
  return bootstrap.size() == kDescriptorSize + kEnvelopeSize
      ? DecodeKeySource(bootstrap.first(kDescriptorSize), parameters)
      : FileStatus::kIntegrity;
}
}  // namespace

struct EncryptedProfile::DecayState {
  std::mutex mutex;
  std::condition_variable changed;
  bool stop = false;
  // Counts notifications: one that arrives while the thread works, or just as a
  // wait times out, must not be lost.
  uint64_t changes = 0;
  std::shared_ptr<RecordFileSystem> files;
  std::function<void()> native;
  void Notify() {
    ++changes;
    changed.notify_all();
  }
};

EncryptedProfile::EncryptedProfile(base::FilePath path)
    : decay_(std::make_shared<DecayState>()), path_(std::move(path)) {}
EncryptedProfile::~EncryptedProfile() {
  {
    std::lock_guard lock(decay_->mutex);
    decay_->stop = true;
    decay_->Notify();
  }
  if (decay_thread_.joinable()) decay_thread_.join();
  Lock();
}

void EncryptedProfile::StartDecay(const std::shared_ptr<RecordFileSystem>& files) {
  std::lock_guard lock(decay_->mutex);
  decay_->files = files;
  decay_->native = {};
  decay_->Notify();
  if (decay_thread_.joinable()) return;
  decay_thread_ = std::thread([state = decay_] {
    std::unique_lock lock(state->mutex);
    while (!state->stop) {
      DecayPolicy policy;
      if (!state->files || !state->files->unlocked()) {
        state->changed.wait(lock);
        continue;
      }
      const auto changes = state->changes;
      const auto policy_status = ReadDecayPolicy(*state->files, &policy);
      if (policy_status != FileStatus::kOk) {
        state->files->Lock();
        state->changed.wait(lock);
        continue;
      }
      std::optional<std::chrono::steady_clock::time_point> next_decay;
      if (policy.period_us) {
        // The same engine timer runs before CefInitialize and without any UI.
        // Binding native owners serializes against the standalone sweep here.
        if (state->native) state->native();
        else if (DecayBeforeAdmission(state->files) != FileStatus::kOk) state->files->Lock();
        next_decay = std::chrono::steady_clock::now() + std::chrono::microseconds(
            std::min<int64_t>(policy.period_us, 60 * 1000000LL));
      }
      // Records without a store open keep what a crash left until this gets to
      // them. An integrity error closes the profile, as it did at unlock.
      bool more = true;
      while (more && state->changes == changes) {
        state->changed.wait_for(lock, kCleanupPause);
        if (state->changes != changes ||
            (next_decay && std::chrono::steady_clock::now() >= *next_decay) ||
            state->files->CollectLeftovers(&more) != FileStatus::kOk) break;
      }
      const auto notified = [&] { return state->changes != changes; };
      if (next_decay) state->changed.wait_until(lock, *next_decay, notified);
      else state->changed.wait(lock, notified);
    }
  });
}

FileStatus EncryptedProfile::SetDecayPolicy(DecayPolicy policy) {
  std::lock_guard lock(mutex_);
  if (!files_ || busy_ || locking_) return FileStatus::kDenied;
  std::lock_guard decay_lock(decay_->mutex);
  const auto status = WriteDecayPolicy(*files_, policy);
  decay_->Notify();
  return status;
}
FileStatus EncryptedProfile::GetDecayPolicy(DecayPolicy* policy) const {
  std::lock_guard lock(mutex_);
  return files_ && !busy_ && !locking_ ? ReadDecayPolicy(*files_, policy) : FileStatus::kDenied;
}
void EncryptedProfile::BindNativeDecay(const std::shared_ptr<RecordFileSystem>& files,
                                       std::function<void()> handler) {
  std::lock_guard lock(decay_->mutex);
  if (decay_->files == files) decay_->native = std::move(handler);
}

FileStatus EncryptedProfile::Create(const base::FilePath& path, KeySource& source,
                                     std::unique_ptr<EncryptedProfile>* out) {
  KeySourceParameters parameters;
  parameters.kind = source.kind();
  auto status = RandomId(&parameters.salt);
  if (status != FileStatus::kOk) {
    return status;
  }
  auto descriptor = EncodeKeySource(parameters);
  KeySourceParameters validated;
  status = DecodeKeySource(descriptor, &validated);
  if (status != FileStatus::kOk) {
    return status;
  }
  SecretKey kek;
  status = source.Create(parameters, &kek);
  if (status != FileStatus::kOk) {
    return status;
  }
  SecretKey profile_key;
  status = RandomKey(&profile_key);
  if (status != FileStatus::kOk) {
    return status;
  }
  std::vector<uint8_t> envelope;
  status = WrapKey(kek, profile_key, descriptor, &envelope);
  kek.Clear();
  if (status != FileStatus::kOk) {
    return status;
  }
  descriptor.insert(descriptor.end(), envelope.begin(), envelope.end());
  auto profile = std::unique_ptr<EncryptedProfile>(new EncryptedProfile(path));
  status = RecordFileSystem::Create(path, std::move(profile_key),
                                      std::move(descriptor), &profile->files_);
  if (status == FileStatus::kOk) {
    profile->StartDecay(profile->files_);
    *out = std::move(profile);
  }
  return status;
}

FileStatus EncryptedProfile::Open(const base::FilePath& path,
                                   std::unique_ptr<EncryptedProfile>* out) {
  std::vector<uint8_t> bootstrap;
  auto status = RecordFileSystem::ReadBootstrap(path, &bootstrap);
  KeySourceParameters parameters;
  if (status == FileStatus::kOk) {
    status = ParseBootstrap(bootstrap, &parameters);
  }
  if (status == FileStatus::kOk) {
    out->reset(new EncryptedProfile(path));
  }
  return status;
}

FileStatus EncryptedProfile::Unlock(KeySource& source) {
  base::UnguessableToken operation;
  {
    std::lock_guard lock(mutex_);
    if (busy_ || locking_) {
      return FileStatus::kBusy;
    }
    if (files_) {
      return FileStatus::kExists;
    }
    busy_ = true;
    operation_ = operation = base::UnguessableToken::Create();
  }
  // Source callbacks can reenter state/Lock. A cancellation invalidates this
  // operation, but leaves busy set until its keys and opened store are wiped.
  std::shared_ptr<RecordFileSystem> opened;
  auto status = [&] {
    std::vector<uint8_t> bootstrap;
    auto result = RecordFileSystem::ReadBootstrap(path_, &bootstrap);
    KeySourceParameters parameters;
    if (result == FileStatus::kOk) {
      result = ParseBootstrap(bootstrap, &parameters);
    }
    if (result != FileStatus::kOk || parameters.kind != source.kind()) {
      return result == FileStatus::kOk ? FileStatus::kDenied : result;
    }
    SecretKey kek;
    result = source.Derive(parameters, &kek);
    if (result != FileStatus::kOk) {
      return result;
    }
    SecretKey profile_key;
    result = UnwrapKey(kek, base::span(bootstrap).last(kEnvelopeSize),
                        base::span(bootstrap).first(kDescriptorSize), &profile_key);
    kek.Clear();
    if (result != FileStatus::kOk) {
      // Wrong credentials or an altered envelope both fail authentication.
      return result;
    }
    result = RecordFileSystem::Open(path_, std::move(profile_key), &opened);
    if (result == FileStatus::kOk && opened->bootstrap() != bootstrap) {
      opened->Lock();
      opened.reset();
      return FileStatus::kIntegrity;
    }
    // Opened is private to this operation until policy loading, reference
    // pruning and key-first expiration have all completed successfully.
    if (result == FileStatus::kOk) result = DecayBeforeAdmission(opened);
    return result;
  }();
  std::shared_ptr<RecordFileSystem> old_locked;
  bool cleanup_pending = false;
  {
    std::lock_guard lock(mutex_);
    if (operation_ != operation) {
      status = FileStatus::kDenied;
    }
    if (status == FileStatus::kOk) {
      old_locked = std::move(locked_files_);
      files_ = std::move(opened);
      StartDecay(files_);
    }
    cleanup_pending = static_cast<bool>(opened);
    if (!cleanup_pending) {
      busy_ = false;
    }
  }
  if (opened) {
    opened->Lock();
  }
  if (cleanup_pending) {
    std::lock_guard lock(mutex_);
    busy_ = false;
  }
  return status;
}

FileStatus EncryptedProfile::Lock() {
  std::shared_ptr<RecordFileSystem> files;
  {
    std::lock_guard lock(mutex_);
    operation_ = base::UnguessableToken::Create();
    if (busy_ || locking_) {
      // Cancel an outstanding unlock, but do not acknowledge key destruction
      // while its provider is still running. In particular this is safe when
      // called reentrantly by that provider: waiting here would deadlock it.
      return FileStatus::kBusy;
    }
    locking_ = true;
    files = std::move(files_);
  }
  const auto status = files ? files->Lock() : FileStatus::kOk;
  if (files) {
    std::shared_ptr<RecordFileSystem> old;
    {
      std::lock_guard lock(mutex_);
      old = std::move(locked_files_);
      locked_files_ = std::move(files);
    }
  }
  {
    std::lock_guard lock(mutex_);
    locking_ = false;
  }
  return status;
}

bool EncryptedProfile::unlocked() const {
  return state() == ProfileState::kUnlocked;
}
ProfileState EncryptedProfile::state() const {
  std::lock_guard lock(mutex_);
  if (busy_ || locking_) {
    return ProfileState::kTransition;
  }
  return !files_ ? ProfileState::kLocked
                : files_->unlocked() ? ProfileState::kUnlocked : ProfileState::kError;
}
std::shared_ptr<RecordFileSystem> EncryptedProfile::files() const {
  std::lock_guard lock(mutex_);
  return files_;
}
bool EncryptedProfile::KeysClearedForTesting() const {
  std::shared_ptr<RecordFileSystem> locked;
  {
    std::lock_guard lock(mutex_);
    if (files_ || busy_ || locking_) {
      return false;
    }
    locked = locked_files_;
  }
  return !locked || locked->KeysClearedForTesting();
}
}  // namespace alloy::site_records
