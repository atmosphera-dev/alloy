// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_ENCRYPTED_PROFILE_H_
#define BRAVE_ALLOY_SITE_RECORDS_ENCRYPTED_PROFILE_H_

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "base/functional/function_ref.h"
#include "brave/alloy/site_records/key_source.h"
#include "brave/alloy/site_records/record_file_system.h"
#include "brave/alloy/site_records/site_record_decay.h"

namespace alloy::site_records {

// How long the background cleanup waits after |failed_rounds| rounds in a row
// that could not finish a record. The pause grows, and after the last one the
// cleanup rests until a record needs it again or the profile is unlocked.
std::optional<std::chrono::milliseconds> CleanupRetryPause(int failed_rounds);

enum class ProfileState { kLocked, kUnlocked, kTransition, kError };

// What came of changing a password. The old one counts unless it says otherwise.
enum class PasswordChange {
  // Only the new password opens the profile now.
  kChanged,
  // The current password is another one.
  kWrong,
  // The profile is not unlocked, or a lock came first.
  kLocked,
  // Anything else. state() is kError if data that waited could not be saved.
  kFailed,
  // The new password is in place, but after a loss of power it can be the old one.
  // state() is kError.
  kUncertain,
};

// A profile lifecycle, independent of Chromium Profile creation. It can be
// opened while locked, before any browser context or private prefs are read.
// Provider calls and filesystem teardown execute outside its lifecycle mutex.
class EncryptedProfile {
 public:
  static FileStatus Create(const base::FilePath& path, KeySource& source,
                           std::unique_ptr<EncryptedProfile>* out);
  static FileStatus Open(const base::FilePath& path,
                         std::unique_ptr<EncryptedProfile>* out);
  ~EncryptedProfile();
  FileStatus Unlock(KeySource& source);
  FileStatus Lock();
  // Wraps the profile key with a key from |next| instead of |current|. Takes as long
  // as two unlocks. A lock does not wait for that, only for the short write at the end,
  // and state() stays as it is. |admitted| is asked on the way, at last when nothing can
  // come between its answer and the write: false means that a lock is on its way. It
  // must return at once. Both passwords are wiped whatever comes of it. This object has
  // to outlive the call.
  PasswordChange ChangePassword(PasswordKeySource& current, PasswordKeySource& next,
                                base::FunctionRef<bool()> admitted);
  bool unlocked() const;
  ProfileState state() const;
  std::shared_ptr<RecordFileSystem> files() const;
  FileStatus SetDecayPolicy(DecayPolicy policy);
  FileStatus GetDecayPolicy(DecayPolicy* policy) const;
  // Once native owners exist, their original settings queue owns the R13 UI
  // barrier. The handler only schedules work and must never block on UI.
  void BindNativeDecay(const std::shared_ptr<RecordFileSystem>& files,
                       std::function<void()> handler);
  // Removes what crashes and damaged files left in records nobody opens, on a
  // thread of its own. The engine calls this when it first uses the profile, once
  // for each unlock. It must not run earlier: an app may unlock before
  // CefInitialize, whose sandbox check forks and may end the process when another
  // thread opens a file at that moment. Returns at once and does no file work.
  void StartCleanup(const std::shared_ptr<RecordFileSystem>& files);
  bool KeysClearedForTesting() const;

 private:
  explicit EncryptedProfile(base::FilePath path);
  // `swept` is the policy that was just read and applied, so that the timer opens
  // no file before its first interval is over or the policy changes.
  void StartDecay(const std::shared_ptr<RecordFileSystem>& files, DecayPolicy swept);
  void ObserveLeftovers(const std::shared_ptr<RecordFileSystem>& files);
  struct DecayState;
  std::shared_ptr<DecayState> decay_;
  std::thread decay_thread_;
  struct CleanupState;
  std::shared_ptr<CleanupState> cleanup_;
  std::thread cleanup_thread_;
  const base::FilePath path_;
  mutable std::mutex mutex_;
  bool busy_ = false;
  bool locking_ = false;
  // Apart from |busy_|, which would refuse a lock and show in state().
  bool changing_password_ = false;
  base::UnguessableToken operation_;
  std::shared_ptr<RecordFileSystem> files_;
  // Retain a locked, wiped coordinator so tests can observe actual buffers.
  std::shared_ptr<RecordFileSystem> locked_files_;
};
}  // namespace alloy::site_records
#endif  // BRAVE_ALLOY_SITE_RECORDS_ENCRYPTED_PROFILE_H_
