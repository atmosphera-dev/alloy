// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/encrypted_profile.h"

#include <utility>
#include <condition_variable>
#include <algorithm>
#include <chrono>
#include <mutex>
#include <optional>

#include "third_party/abseil-cpp/absl/cleanup/cleanup.h"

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

// Starts a bootstrap for |source|: a descriptor with a new random salt, and the key
// that the source gives for it.
FileStatus StartBootstrap(KeySource& source, std::vector<uint8_t>* descriptor,
                          SecretKey* kek) {
  KeySourceParameters parameters;
  parameters.kind = source.kind();
  auto status = RandomId(&parameters.salt);
  if (status != FileStatus::kOk) {
    return status;
  }
  *descriptor = EncodeKeySource(parameters);
  KeySourceParameters validated;
  status = DecodeKeySource(*descriptor, &validated);
  return status == FileStatus::kOk ? source.Create(parameters, kek) : status;
}

// Completes it with the wrapped profile key.
FileStatus FinishBootstrap(const SecretKey& kek, const SecretKey& profile_key,
                           std::vector<uint8_t> descriptor,
                           std::vector<uint8_t>* bootstrap) {
  std::vector<uint8_t> envelope;
  const auto status = WrapKey(kek, profile_key, descriptor, &envelope);
  if (status == FileStatus::kOk) {
    *bootstrap = std::move(descriptor);
    bootstrap->insert(bootstrap->end(), envelope.begin(), envelope.end());
  }
  return status;
}

// Of a bootstrap that ParseBootstrap() has accepted. A wrong key and an altered
// envelope both fail authentication.
FileStatus UnwrapProfileKey(const SecretKey& kek, base::span<const uint8_t> bootstrap,
                            SecretKey* profile_key) {
  return UnwrapKey(kek, bootstrap.last(kEnvelopeSize), bootstrap.first(kDescriptorSize),
                   profile_key);
}

// The result of a change that has not got as far as writing.
PasswordChange Refusal(FileStatus status) {
  return status == FileStatus::kDenied ? PasswordChange::kLocked : PasswordChange::kFailed;
}

PasswordChange ChangePasswordOf(RecordFileSystem& files, PasswordKeySource& current,
                                PasswordKeySource& next,
                                base::FunctionRef<bool()> admitted) {
  if (!admitted()) {
    return PasswordChange::kLocked;
  }
  const auto bootstrap = files.bootstrap();
  KeySourceParameters parameters;
  if (ParseBootstrap(bootstrap, &parameters) != FileStatus::kOk ||
      parameters.kind != current.kind() || next.empty()) {
    return PasswordChange::kFailed;
  }
  if (current.empty()) {
    return PasswordChange::kWrong;
  }
  SecretKey kek;
  auto status = current.Derive(parameters, &kek);
  if (status != FileStatus::kOk) {
    return PasswordChange::kFailed;
  }
  bool right = false;
  status = files.CheckBootstrapKey(
      [&](base::span<const uint8_t> present, SecretKey* profile_key) {
        return UnwrapProfileKey(kek, present, profile_key);
      }, &right);
  kek.Clear();
  if (status != FileStatus::kOk) {
    return Refusal(status);
  }
  if (!right) {
    return PasswordChange::kWrong;
  }
  // Spares a lock that came meanwhile the second half of these secrets.
  if (!admitted()) {
    return PasswordChange::kLocked;
  }
  std::vector<uint8_t> descriptor;
  status = StartBootstrap(next, &descriptor, &kek);
  if (status != FileStatus::kOk) {
    return PasswordChange::kFailed;
  }
  status = files.ReplaceBootstrap(admitted,
      [&](const SecretKey& profile_key, std::vector<uint8_t>* replacement) {
        return FinishBootstrap(kek, profile_key, descriptor, replacement);
      });
  return status == FileStatus::kOk ? PasswordChange::kChanged
         : status == FileStatus::kCommitUncertain ? PasswordChange::kUncertain
                                                  : Refusal(status);
}
}  // namespace

struct EncryptedProfile::DecayState {
  std::mutex mutex;
  std::condition_variable changed;
  bool stop = false;
  std::shared_ptr<RecordFileSystem> files;
  std::function<void()> native;
  // Set until the timer has waited for the first time after an unlock.
  std::optional<DecayPolicy> swept;
};

// Its mutex is only ever taken for a moment and never held while files are
// used: the observer signals here from under their commit barrier.
struct EncryptedProfile::CleanupState {
  std::mutex mutex;
  std::condition_variable changed;
  bool stop = false;
  uint64_t signals = 0;
  std::weak_ptr<RecordFileSystem> files;

  void Signal() {
    std::lock_guard lock(mutex);
    ++signals;
    changed.notify_all();
  }
  void Run();
};

std::optional<std::chrono::milliseconds> CleanupRetryPause(int failed_rounds) {
  constexpr int kRounds = 8;
  if (failed_rounds < 1 || failed_rounds > kRounds) {
    return std::nullopt;
  }
  return std::chrono::seconds(1 << (failed_rounds - 1));
}

void EncryptedProfile::CleanupState::Run() {
  std::unique_lock lock(mutex);
  int failed_rounds = 0;
  while (!stop) {
    const auto seen = signals;
    LeftoverRound round;
    bool closed = false;
    while (round.more && !closed && !stop) {
      changed.wait_for(lock, kCleanupPause, [&] { return stop; });
      if (stop) {
        return;
      }
      auto current = files.lock();
      lock.unlock();
      if (current) {
        // Damage closes the profile, as it does for every other read.
        current->CollectLeftovers(&round);
      }
      closed = !current || !current->unlocked();
      // This can be the last owner, and closing files may signal here.
      current.reset();
      lock.lock();
    }
    const auto signalled = [&] { return stop || signals != seen; };
    const auto pause = closed || round.failed.empty()
                           ? std::nullopt : CleanupRetryPause(++failed_rounds);
    const bool news = pause ? changed.wait_for(lock, *pause, signalled)
                            : (changed.wait(lock, signalled), true);
    if (news) {
      failed_rounds = 0;
    }
  }
}

EncryptedProfile::EncryptedProfile(base::FilePath path)
    : decay_(std::make_shared<DecayState>()),
      cleanup_(std::make_shared<CleanupState>()), path_(std::move(path)) {}
EncryptedProfile::~EncryptedProfile() {
  {
    std::lock_guard lock(decay_->mutex);
    decay_->stop = true;
    decay_->changed.notify_all();
  }
  {
    std::lock_guard lock(cleanup_->mutex);
    cleanup_->stop = true;
    cleanup_->changed.notify_all();
  }
  if (decay_thread_.joinable()) decay_thread_.join();
  // Lock first: it makes a walk that is still running give way.
  Lock();
  if (cleanup_thread_.joinable()) cleanup_thread_.join();
}

void EncryptedProfile::ObserveLeftovers(const std::shared_ptr<RecordFileSystem>& files) {
  files->SetLeftoverObserver([state = std::weak_ptr(cleanup_)] {
    if (const auto cleanup = state.lock()) cleanup->Signal();
  });
}

void EncryptedProfile::StartCleanup(const std::shared_ptr<RecordFileSystem>& files) {
  std::lock_guard profile_lock(mutex_);
  if (!files || files_ != files) return;
  {
    std::lock_guard lock(cleanup_->mutex);
    cleanup_->files = files;
  }
  cleanup_->Signal();
  if (!cleanup_thread_.joinable())
    cleanup_thread_ = std::thread([state = cleanup_] { state->Run(); });
}

void EncryptedProfile::StartDecay(const std::shared_ptr<RecordFileSystem>& files,
                                  DecayPolicy swept) {
  std::lock_guard lock(decay_->mutex);
  decay_->files = files;
  decay_->native = {};
  decay_->swept = swept;
  decay_->changed.notify_all();
  if (decay_thread_.joinable()) return;
  decay_thread_ = std::thread([state = decay_] {
    std::unique_lock lock(state->mutex);
    while (!state->stop) {
      DecayPolicy policy;
      if (!state->files || !state->files->unlocked()) {
        state->changed.wait(lock);
        continue;
      }
      const auto swept = std::exchange(state->swept, std::nullopt);
      if (swept) policy = *swept;
      const auto policy_status =
          swept ? FileStatus::kOk : ReadDecayPolicy(*state->files, &policy);
      if (policy_status != FileStatus::kOk) state->files->Lock();
      if (policy_status != FileStatus::kOk || !policy.period_us) {
        state->changed.wait(lock);
        continue;
      }
      // The same engine timer runs before CefInitialize and without any UI.
      // Binding native owners serializes against the standalone sweep here.
      if (swept) {
        // Nothing is due yet.
      } else if (state->native) state->native();
      else if (DecayBeforeAdmission(state->files) != FileStatus::kOk) state->files->Lock();
      state->changed.wait_for(lock, std::chrono::microseconds(
          std::min<int64_t>(policy.period_us, 60 * 1000000LL)));
    }
  });
}

FileStatus EncryptedProfile::SetDecayPolicy(DecayPolicy policy) {
  std::lock_guard lock(mutex_);
  if (!files_ || busy_ || locking_) return FileStatus::kDenied;
  std::lock_guard decay_lock(decay_->mutex);
  const auto status = WriteDecayPolicy(*files_, policy);
  decay_->swept.reset();
  decay_->changed.notify_all();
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
  std::vector<uint8_t> descriptor;
  SecretKey kek;
  auto status = StartBootstrap(source, &descriptor, &kek);
  if (status != FileStatus::kOk) {
    return status;
  }
  SecretKey profile_key;
  status = RandomKey(&profile_key);
  if (status != FileStatus::kOk) {
    return status;
  }
  std::vector<uint8_t> bootstrap;
  status = FinishBootstrap(kek, profile_key, std::move(descriptor), &bootstrap);
  kek.Clear();
  if (status != FileStatus::kOk) {
    return status;
  }
  auto profile = std::unique_ptr<EncryptedProfile>(new EncryptedProfile(path));
  status = RecordFileSystem::Create(path, std::move(profile_key),
                                      std::move(bootstrap), &profile->files_);
  if (status == FileStatus::kOk) {
    profile->StartDecay(profile->files_, {});
    profile->ObserveLeftovers(profile->files_);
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
  DecayPolicy swept;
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
    result = UnwrapProfileKey(kek, bootstrap, &profile_key);
    kek.Clear();
    if (result != FileStatus::kOk) {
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
    if (result == FileStatus::kOk) result = ReadDecayPolicy(*opened, &swept);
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
      StartDecay(files_, swept);
      ObserveLeftovers(files_);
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

PasswordChange EncryptedProfile::ChangePassword(PasswordKeySource& current,
                                                PasswordKeySource& next,
                                                base::FunctionRef<bool()> admitted) {
  const absl::Cleanup wipe = [&] {
    current.Clear();
    next.Clear();
  };
  std::shared_ptr<RecordFileSystem> files;
  {
    std::lock_guard lock(mutex_);
    if (!files_) {
      return PasswordChange::kLocked;
    }
    if (changing_password_) {
      return PasswordChange::kFailed;
    }
    changing_password_ = true;
    // The change belongs to these files. After a lock and another unlock the profile
    // has others, and these refuse.
    files = files_;
  }
  const auto result = ChangePasswordOf(*files, current, next, admitted);
  std::lock_guard lock(mutex_);
  changing_password_ = false;
  return result;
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
