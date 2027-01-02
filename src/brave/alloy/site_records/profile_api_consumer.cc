// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// An SDK-side consumer: use the generated C++ wrapper, not engine internals.
#include "include/alloy/alloy_profile.h"
#include "include/cef_api_hash.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>

namespace {
int failures = 0;
constexpr char kPassword[] = "CPP_PROFILE_PASSWORD_09fd1d7c\xc3\xa4\xf0\x9f\x8c\xb1";
constexpr char kNextPassword[] = "CPP_PROFILE_NEXT_6b20\xc3\xb6";
void Check(bool condition, const char* name) {
  if (!condition) {
    std::fprintf(stderr, "FAIL cpp-profile-%s\n", name);
    ++failures;
  }
}

class Source final : public AlloyKeySource {
 public:
  CefRefPtr<AlloyProfile> profile;
  int calls = 0;
  bool cancel = false;
  bool DeriveKey(const void* salt, size_t salt_size,
                   void* key, size_t key_size) override {
    ++calls;
    if (salt_size != 32 || key_size != 32) return false;
    if (profile) {
      Check(profile->GetState() == ALLOY_PROFILE_TRANSITION, "callback-state");
      if (cancel) Check(!profile->Lock(), "callback-cancel");
    }
    std::array<uint8_t, 32> input{};
    std::array<uint8_t, 32> output{};
    std::memcpy(input.data(), salt, input.size());
    for (size_t i = 0; i < output.size(); ++i) output[i] = input[i] ^ 0xa6;
    std::memcpy(key, output.data(), output.size());
    return true;
  }
 private:
  ~Source() override = default;
  IMPLEMENT_REFCOUNTING(Source);
};

// Every answer of a change that needs no error and no second caller, and that exactly
// the password it names opens the profile. Leaves the profile locked with |kPassword|.
void CheckPasswordChange(CefRefPtr<AlloyProfile> profile, const CefString& malformed) {
  const auto refused = [&](const CefString& current, const CefString& next,
                           alloy_password_result_t expected, const char* name) {
    Check(profile->ChangePassword(current, next) == expected, name);
    Check(profile->GetState() == ALLOY_PROFILE_UNLOCKED, name);
  };
  refused("wrong-password", kNextPassword, ALLOY_PASSWORD_WRONG, "change-wrong");
  refused("", kNextPassword, ALLOY_PASSWORD_WRONG, "change-empty-current");
  refused(malformed, kNextPassword, ALLOY_PASSWORD_WRONG, "change-malformed-current");
  refused(kPassword, "", ALLOY_PASSWORD_FAILED, "change-empty-next");
  refused(kPassword, malformed, ALLOY_PASSWORD_FAILED, "change-malformed-next");
  refused(kPassword, kPassword, ALLOY_PASSWORD_CHANGED, "change-same-again");

  std::atomic<bool> done{false};
  auto result = ALLOY_PASSWORD_FAILED;
  std::thread change([&] {
    result = profile->ChangePassword(kPassword, kNextPassword);
    done = true;
  });
  bool only_unlocked = true;
  while (!done) only_unlocked &= profile->GetState() == ALLOY_PROFILE_UNLOCKED;
  change.join();
  Check(result == ALLOY_PASSWORD_CHANGED, "change");
  Check(only_unlocked, "change-state");
  Check(profile->Lock(), "change-lock");
  Check(profile->ChangePassword(kNextPassword, kPassword) == ALLOY_PASSWORD_LOCKED, "change-locked");
  Check(!profile->UnlockWithPassword(kPassword), "change-old-refused");
  Check(profile->UnlockWithPassword(kNextPassword), "change-new-unlocks");

  // A lock is accepted meanwhile. Which of them was first decides, and the answer says it.
  std::thread back([&] { result = profile->ChangePassword(kNextPassword, kPassword); });
  Check(profile->Lock(), "change-lock-meanwhile");
  back.join();
  Check(profile->GetState() == ALLOY_PROFILE_LOCKED, "change-locked-meanwhile-state");
  Check(result == ALLOY_PASSWORD_LOCKED || result == ALLOY_PASSWORD_CHANGED, "change-locked-meanwhile");
  const bool changed = result == ALLOY_PASSWORD_CHANGED;
  Check(!profile->UnlockWithPassword(changed ? kNextPassword : kPassword), "change-meanwhile-other-refused");
  Check(profile->UnlockWithPassword(changed ? kPassword : kNextPassword), "change-meanwhile-unlock");
  if (!changed)
    Check(profile->ChangePassword(kNextPassword, kPassword) == ALLOY_PASSWORD_CHANGED, "change-back");
  Check(profile->Lock(), "change-last-lock");
}

// The app lets go of the profile while a call is under way.
void CheckLastReference(const std::string& path) {
  auto profile = AlloyOpenProfile(path);
  Check(profile && profile->UnlockWithPassword(kPassword), "release-unlock");
  if (!profile) return;
  auto result = ALLOY_PASSWORD_FAILED;
  std::thread change([&result, profile]() mutable {
    result = profile->ChangePassword(kPassword, kNextPassword);
    profile = nullptr;
  });
  profile = nullptr;
  change.join();
  Check(result == ALLOY_PASSWORD_CHANGED, "release-change");
  profile = AlloyOpenProfile(path);
  Check(profile && profile->GetState() == ALLOY_PROFILE_LOCKED, "release-locked");
  if (!profile) return;
  Check(!profile->UnlockWithPassword(kPassword), "release-old-refused");
  Check(profile->UnlockWithPassword(kNextPassword), "release-new-unlocks");
}

// A process that was killed holds its profile until the system has taken it down. Until
// then nobody can open it, which says nothing about a password. Null if it stays so.
CefRefPtr<AlloyProfile> OpenOnceFree(const std::string& path) {
  CefRefPtr<AlloyProfile> profile;
  int looks = 0;
  for (; !(profile = AlloyOpenProfile(path)) && looks < 600; ++looks)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  if (looks) std::printf("HELD %d\n", looks);
  return profile;
}

// Which of the two passwords opens the profile: 1, 2, both as 3, or none as 0. Negative
// if the profile itself cannot be opened.
int WhichOpens(const std::string& path) {
  int opens = 0;
  for (const auto* password : {kPassword, kNextPassword}) {
    auto profile = OpenOnceFree(path);
    if (!profile) return -1;
    if (profile->UnlockWithPassword(password)) opens |= password == kPassword ? 1 : 2;
  }
  return opens;
}

// Changes the password back and forth, with a setting saved right after each time, until
// |rounds| are over or something kills the process. Zero goes on for ever.
int ChangeAgainAndAgain(const std::string& path, long rounds) {
  const int opens = WhichOpens(path);
  Check(opens == 1 || opens == 2, "again-one-opens");
  if (failures) return 1;
  bool first = opens == 1;
  auto profile = AlloyOpenProfile(path);
  Check(profile && profile->UnlockWithPassword(first ? kPassword : kNextPassword), "again-unlock");
  if (failures) return 1;
  std::puts("READY");
  std::fflush(stdout);
  for (long round = 0; !rounds || round < rounds; ++round, first = !first) {
    const auto result = profile->ChangePassword(first ? kPassword : kNextPassword, first ? kNextPassword : kPassword);
    if (result != ALLOY_PASSWORD_CHANGED) {
      std::fprintf(stderr, "again-change answer %d state %d\n", static_cast<int>(result), static_cast<int>(profile->GetState()));
      return 1;
    }
    Check(profile->SetDecaySettings(86400 + round % 100, ALLOY_DECAY_SINCE_LAST_VISIT), "again-setting");
    if (failures) return 1;
  }
  Check(profile->Lock(), "again-lock");
  profile = nullptr;
  Check(WhichOpens(path) == (first ? 1 : 2), "again-only-the-last");
  if (failures) return 1;
  std::puts("PASS profile-password-changes");
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2 || argc > 4) return 2;
  const auto* hash = cef_api_hash(CEF_API_VERSION, 0);
  Check(hash && std::strcmp(hash, CEF_API_HASH_PLATFORM) == 0, "api-hash");
  if (failures) return 1;
  if (argc == 4) return std::strcmp(argv[1], "--change") ? 2 : ChangeAgainAndAgain(argv[3], std::atol(argv[2]));
  if (argc == 3 && !std::strcmp(argv[1], "--which")) {
    const int opens = WhichOpens(argv[2]);
    if (opens < 0) return 1;
    std::printf("OPENS %d\n", opens);
    return 0;
  }
  if (argc == 3) {
    if (std::strcmp(argv[1], "--keyring")) return 2;
    int result = ALLOY_KEYRING_FAILED;
    auto keyring_profile = AlloyCreateProfileWithKeyring(argv[2], result);
    Check(keyring_profile && result == ALLOY_KEYRING_OK, "keyring-create");
    if (!keyring_profile) return 1;
    Check(keyring_profile->Lock(), "keyring-lock");
    keyring_profile = nullptr;
    keyring_profile = AlloyOpenProfile(argv[2]);
    Check(static_cast<bool>(keyring_profile), "keyring-reopen");
    if (!keyring_profile) return 1;
    Check(keyring_profile->UnlockWithKeyring() == ALLOY_KEYRING_OK, "keyring-unlock");
    Check(keyring_profile->GetState() == ALLOY_PROFILE_UNLOCKED, "keyring-state");
    Check(keyring_profile->ChangePassword(kPassword, kNextPassword) == ALLOY_PASSWORD_FAILED, "keyring-has-no-password");
    Check(keyring_profile->GetState() == ALLOY_PROFILE_UNLOCKED, "keyring-state-kept");
    Check(keyring_profile->Lock(), "keyring-relock");
    if (failures) return 1;
    std::puts("PASS profile-api-keyring-cpp-wrapper");
    return 0;
  }
  CefString malformed;
  malformed.FromString16(std::u16string(1, static_cast<char16_t>(0xd800)));
  Check(!AlloyCreateProfile(std::string(argv[1]) + "/invalid-unicode", malformed),
        "malformed-password-refused");
  const std::string path = std::string(argv[1]) + "/cpp-password";
  auto profile = AlloyCreateProfile(path, kPassword);
  Check(static_cast<bool>(profile), "create");
  if (!profile) return 1;
  Check(profile->GetState() == ALLOY_PROFILE_UNLOCKED, "created-state");
  int64_t period = -1; int timebase = -1;
  Check(profile->GetDecaySettings(period, timebase) && period == 0 &&
      timebase == ALLOY_DECAY_SINCE_LAST_VISIT, "decay-no-default");
  Check(profile->SetDecaySettings(86400, ALLOY_DECAY_SINCE_LAST_VISIT), "decay-persist");
  Check(profile->Lock(), "lock");
  Check(!profile->UnlockWithPassword("wrong-password"), "wrong-password");
  profile = nullptr;
  profile = AlloyOpenProfile(path);
  Check(static_cast<bool>(profile), "reopen");
  if (!profile) return 1;
  Check(profile->GetState() == ALLOY_PROFILE_LOCKED, "reopen-state");
  Check(profile->UnlockWithPassword(kPassword), "unicode-unlock");
  Check(profile->GetDecaySettings(period, timebase) && period == 86400, "decay-cold-read");
  CheckPasswordChange(profile, malformed);
  Check(profile->UnlockWithPassword(kPassword), "changed-unlock");
  Check(profile->GetDecaySettings(period, timebase) && period == 86400, "changed-settings-kept");
  profile = nullptr;
  CheckLastReference(path);

  const std::string external_path = std::string(argv[1]) + "/cpp-external";
  CefRefPtr<Source> source = new Source();
  profile = AlloyCreateProfileWithKeySource(external_path, source);
  Check(static_cast<bool>(profile), "external-create");
  if (!profile) return 1;
  Check(source->calls == 1 && source->HasOneRef(), "source-lifetime");
  Check(profile->Lock(), "external-lock");
  source->profile = profile;
  source->cancel = true;
  Check(!profile->UnlockWithKeySource(source), "external-cancel");
  Check(profile->GetState() == ALLOY_PROFILE_LOCKED, "cancel-state");
  source->cancel = false;
  Check(profile->UnlockWithKeySource(source), "external-unlock");
  Check(source->HasOneRef(), "source-lifetime-after-unlock");
  Check(profile->ChangePassword(kPassword, kNextPassword) == ALLOY_PASSWORD_FAILED, "external-has-no-password");
  Check(profile->GetState() == ALLOY_PROFILE_UNLOCKED, "external-state-kept");
  source->profile = nullptr;
  profile = nullptr;
  profile = AlloyOpenProfile(external_path);
  Check(static_cast<bool>(profile), "external-reopen");
  if (profile) Check(profile->GetState() == ALLOY_PROFILE_LOCKED, "external-reopen-state");
  profile = nullptr;
  if (failures) return 1;
  std::puts("PASS profile-api-cpp-wrapper");
  return 0;
}
