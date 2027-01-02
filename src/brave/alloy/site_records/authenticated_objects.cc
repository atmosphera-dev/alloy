// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/authenticated_objects.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>
#include <tuple>
#include <utility>

#include "base/check_op.h"
#include "base/compiler_specific.h"
#include "base/no_destructor.h"
#include "base/posix/eintr_wrapper.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/threading/platform_thread.h"
#include "base/time/time.h"
#include "crypto/aead.h"
#include "crypto/hash.h"
#include "crypto/kdf.h"
#include "third_party/boringssl/src/include/openssl/crypto.h"
#include "third_party/boringssl/src/include/openssl/hmac.h"
#include "third_party/boringssl/src/include/openssl/rand.h"
#include "third_party/boringssl/src/include/openssl/sha.h"

namespace alloy::site_records {
namespace {

constexpr std::string_view kUnfinished = ".alloy-creating-";
constexpr size_t kCipherSize = kRecordChunkSize + 16;
// An object is 16 bytes longer than a page, so it takes two 4 KiB blocks.
constexpr uint64_t kObjectCost = 2 * kRecordChunkSize;
constexpr size_t kMaxBootstrap = 4096;
constexpr size_t kRootPrefix = 8 + 32 + 4;
constexpr std::array<uint8_t, 8> kMagic = {'A', 'L', 'L', 'O', 'Y', 1, 1, 0};
constexpr std::array<uint8_t, 20> kExtentInfo = {
    'a', 'l', 'l', 'o', 'y', '-', 'd', 'a', 't', 'a', '-',
    'e', 'x', 't', 'e', 'n', 't', '-', 'v', '1'};

void Append32(std::vector<uint8_t>* bytes, uint32_t value) {
  for (int shift : {24, 16, 8, 0}) {
    bytes->push_back(static_cast<uint8_t>(value >> shift));
  }
}

void Append64(std::vector<uint8_t>* bytes, uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    bytes->push_back(static_cast<uint8_t>(value >> shift));
  }
}

std::vector<uint8_t> AdditionalData(ObjectType type,
                                    base::span<const uint8_t> binding,
                                    const ObjectId& id,
                                    uint64_t index,
                                    uint32_t plaintext_size = kRecordChunkSize) {
  std::vector<uint8_t> bytes(kMagic.begin(), kMagic.end());
  Append32(&bytes, static_cast<uint32_t>(type));
  Append32(&bytes, binding.size());
  bytes.insert(bytes.end(), binding.begin(), binding.end());
  bytes.insert(bytes.end(), id.begin(), id.end());
  Append64(&bytes, index);
  Append32(&bytes, plaintext_size);
  return bytes;
}

std::array<uint8_t, 12> Nonce(ObjectType type, uint64_t index) {
  std::array<uint8_t, 12> result{};
  const auto tag = static_cast<uint32_t>(type);
  auto bytes = base::span(result);
  for (size_t i = 0; i < 4; ++i) {
    bytes[i] = static_cast<uint8_t>(tag >> (24 - i * 8));
  }
  for (size_t i = 0; i < 8; ++i) {
    bytes[4 + i] = static_cast<uint8_t>(index >> (56 - i * 8));
  }
  return result;
}

SecretKey ExtentKey(const SecretKey& key,
                    const ObjectId& id,
                    ObjectType type) {
  std::vector<uint8_t> info(kExtentInfo.begin(), kExtentInfo.end());
  Append32(&info, static_cast<uint32_t>(type));
  return DeriveKey(key, id, info);
}

// Call right after a failed system call.
FileStatus WriteError() {
  return errno == ENOSPC || errno == EDQUOT ? FileStatus::kNoSpace
                                            : FileStatus::kIo;
}

}  // namespace

bool IsOlderThanItsCreation(base::Time born,
                            base::Time asked,
                            base::Time parent_changed) {
  // Some filesystems keep whole seconds only.
  return born < std::min(asked, parent_changed) - base::Seconds(1);
}

FileStatus ReadFailure(int error) {
  switch (error) {
    case EMFILE:
    case ENFILE:
    case ENOMEM:
      return FileStatus::kTryAgain;
    default:
      return FileStatus::kIntegrity;
  }
}

namespace {

// Shows |visit| each name in a directory until it refuses one.
FileStatus ForEachName(
    int directory,
    base::FunctionRef<FileStatus(const std::string&)> visit) {
  // openat(".") has a position of its own, dup() would share the one of |directory|.
  const int copy = HANDLE_EINTR(
      openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (copy < 0) {
    return FileStatus::kIo;
  }
  DIR* stream = fdopendir(copy);
  if (!stream) {
    close(copy);
    return FileStatus::kIo;
  }
  auto status = FileStatus::kOk;
  while (status == FileStatus::kOk) {
    errno = 0;
    const auto* entry = readdir(stream);
    if (!entry) {
      status = errno ? FileStatus::kIo : FileStatus::kOk;
      break;
    }
    const std::string name(entry->d_name);
    if (name != "." && name != "..") {
      status = visit(name);
    }
  }
  closedir(stream);
  return status;
}

// Makes |name| in the held |parent|. |asked| gets the time before that, from the
// clock that stamps files.
FileStatus MakeDirectory(int parent, const std::string& name, base::Time* asked) {
  timespec now;
  if (clock_gettime(CLOCK_REALTIME_COARSE, &now) != 0) {
    return FileStatus::kIo;
  }
  *asked = base::Time::FromTimeSpec(now);
  if (mkdirat(parent, name.c_str(), 0700) != 0) {
    return errno == EEXIST ? FileStatus::kExists : FileStatus::kIo;
  }
  return FileStatus::kOk;
}

// Nothing says that an opened directory is the one just made, because mkdir()
// gives no handle. Another one that took its place is refused as far as it shows.
FileStatus CheckJustMade(int parent, int directory, base::Time asked) {
  struct stat made, above;
  if (fstat(directory, &made) != 0 || fstat(parent, &above) != 0) {
    return FileStatus::kIo;
  }
  if (made.st_uid != geteuid() || (made.st_mode & 0777) != 0700) {
    return FileStatus::kDenied;
  }
  // Not every filesystem remembers when a file was made.
  struct statx born;
  if (syscall(SYS_statx, directory, "", AT_EMPTY_PATH, STATX_BTIME, &born) ==
          0 &&
      (born.stx_mask & STATX_BTIME) &&
      IsOlderThanItsCreation(
          base::Time::FromTimeSpec({static_cast<time_t>(born.stx_btime.tv_sec),
                                    static_cast<long>(born.stx_btime.tv_nsec)}),
          asked, base::Time::FromTimeSpec(above.st_mtim))) {
    return FileStatus::kDenied;
  }
  return ForEachName(directory,
                     [](const std::string&) { return FileStatus::kDenied; });
}

// Opens |path|, or its last name in |parent| if that is held.
FileStatus OpenDirectory(const base::FilePath& path,
                         const base::File& parent,
                         bool exclusive_owner,
                         base::File* directory) {
  constexpr int kFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  base::File opened(HANDLE_EINTR(
      parent.IsValid()
          ? openat(parent.GetPlatformFile(), path.BaseName().value().c_str(),
                   kFlags)
          : open(path.value().c_str(), kFlags)));
  if (!opened.IsValid()) {
    return errno == ENOENT ? FileStatus::kNotFound : FileStatus::kIo;
  }
  struct stat st;
  if (fstat(opened.GetPlatformFile(), &st) != 0 ||
      st.st_uid != geteuid() || (st.st_mode & 0077) != 0) {
    return FileStatus::kDenied;
  }
  if (exclusive_owner &&
      flock(opened.GetPlatformFile(), LOCK_EX | LOCK_NB) != 0) {
    return FileStatus::kBusy;
  }
  *directory = std::move(opened);
  return FileStatus::kOk;
}

bool ParseId(std::string_view text, ObjectId* out) {
  if (text.size() != 64) {
    return false;
  }
  auto bytes = base::span(*out);
  for (size_t i = 0; i < bytes.size(); ++i) {
    auto nibble = [](char c) -> int {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    const int high = nibble(text[2 * i]);
    const int low = nibble(text[2 * i + 1]);
    if (high < 0 || low < 0) {
      return false;
    }
    bytes[i] = (high << 4) | low;
  }
  return true;
}

FileStatus ParseRoot(base::span<const uint8_t> bytes,
                       ObjectId* id,
                       std::vector<uint8_t>* bootstrap,
                       base::span<const uint8_t>* ciphertext) {
  if (bytes.size() < kRootPrefix + kCipherSize ||
      !std::ranges::equal(bytes.first(kMagic.size()), kMagic)) {
    return FileStatus::kIntegrity;
  }
  base::span(*id).copy_from(bytes.subspan<8, 32>());
  uint32_t length = 0;
  for (uint8_t byte : bytes.subspan<40, 4>()) {
    length = (length << 8) | byte;
  }
  if (length > kMaxBootstrap ||
      bytes.size() != kRootPrefix + length + kCipherSize) {
    return FileStatus::kIntegrity;
  }
  const auto header = bytes.subspan(kRootPrefix, length);
  bootstrap->assign(header.begin(), header.end());
  *ciphertext = bytes.last(kCipherSize);
  return FileStatus::kOk;
}

bool HasRoomForObjects(const DiskSpace& space, uint64_t objects) {
  return (!space.bytes || *space.bytes >= objects * kObjectCost) &&
         (!space.files || *space.files >= objects);
}

// Whether a file can be a root envelope, or what a loss of power left of one.
bool MayBeEnvelope(int directory, const std::string& name) {
  base::File file(HANDLE_EINTR(openat(
      directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)));
  struct stat st;
  if (!file.IsValid() || fstat(file.GetPlatformFile(), &st) != 0 ||
      !S_ISREG(st.st_mode) ||
      static_cast<uint64_t>(st.st_size) >
          kRootPrefix + kMaxBootstrap + kCipherSize) {
    return false;
  }
  std::array<uint8_t, kMagic.size()> start{};
  const auto bytes = base::span(start).first(
      std::min(start.size(), static_cast<size_t>(st.st_size)));
  return bytes.empty() ||
         (file.ReadAndCheck(0, bytes) &&
          (IsZero(bytes) ||
           std::ranges::equal(bytes, base::span(kMagic).first(bytes.size()))));
}

}  // namespace

SecretKey::SecretKey() = default;
SecretKey::SecretKey(base::span<const uint8_t, 32> bytes) {
  base::span(bytes_).copy_from(bytes);
}
SecretKey::SecretKey(SecretKey&& other) noexcept : bytes_(other.bytes_) {
  other.Clear();
}
SecretKey& SecretKey::operator=(SecretKey&& other) noexcept {
  if (this != &other) {
    Clear();
    bytes_ = other.bytes_;
    other.Clear();
  }
  return *this;
}
SecretKey::~SecretKey() {
  Clear();
}
void SecretKey::Clear() {
  Cleanse(bytes_);
}
void Cleanse(base::span<uint8_t> bytes) {
  OPENSSL_cleanse(bytes.data(), bytes.size());
}
uint64_t SealedContentBound(uint64_t content_bytes) {
  // A page of content needs itself and two map pages; both ends of a write can
  // be partial. The rest covers the search paths up to the root.
  constexpr uint64_t kPathObjects = 64;
  return (3 * (content_bytes / kRecordChunkSize + 2) + kPathObjects) *
         kCipherSize;
}
uint64_t SealedEntryBound() {
  // Names are spread evenly by their keyed hash, so a search path is short, and
  // the files of one publication share most of theirs.
  return 16 * kCipherSize;
}
bool IsZero(base::span<const uint8_t> bytes) {
  static constexpr ObjectPage kZero{};
  CHECK_LE(bytes.size(), kZero.size());
  // One call for the whole range: this runs for every map page that is read.
  return bytes.empty() ||
         UNSAFE_BUFFERS(memcmp(bytes.data(), kZero.data(), bytes.size())) == 0;
}
bool HasRoomToWrite(const DiskSpace& space,
                    uint64_t waiting_bytes,
                    uint64_t write_bytes) {
  constexpr uint64_t kReserve = 32 * 1024 * 1024 / kObjectCost;
  const uint64_t reserve = write_bytes ? kReserve : kReserve / 2;
  return HasRoomForObjects(
      space, reserve + (waiting_bytes + SealedContentBound(write_bytes)) / kCipherSize);
}
bool HasRoomToPublishTwice(const DiskSpace& space, uint64_t waiting_bytes) {
  // The bootstrap makes a root longer than an object, so each counts as two.
  constexpr uint64_t kRoots = 2 * 2;
  return HasRoomForObjects(
      space, kRoots + (waiting_bytes + SealedEntryBound()) / kCipherSize);
}
FileStatus RandomId(ObjectId* id) {
  // BoringSSL's OS RNG aborts on entropy failure, rather than using a weak
  // fallback. Preserve its explicit failure return too.
  return RAND_bytes(id->data(), id->size()) == 1 ? FileStatus::kOk
                                                : FileStatus::kIo;
}
FileStatus RandomKey(SecretKey* key) {
  ObjectId bytes{};
  const auto status = RandomId(&bytes);
  if (status == FileStatus::kOk) {
    *key = SecretKey(bytes);
  }
  Cleanse(bytes);
  return status;
}
bool SameKey(const SecretKey& a, const SecretKey& b) {
  return CRYPTO_memcmp(a.bytes().data(), b.bytes().data(), a.bytes().size()) == 0;
}
SecretKey DeriveKey(const SecretKey& key,
                    base::span<const uint8_t> salt,
                    base::span<const uint8_t> info) {
  auto bytes = crypto::kdf::Hkdf<32>(crypto::hash::kSha256, key.bytes(), salt,
                                      info);
  SecretKey result(bytes);
  Cleanse(bytes);
  return result;
}
ObjectId KeyedName(const SecretKey& key, base::span<const uint8_t> name) {
  ObjectId result{};
  unsigned int length = 0;
  HMAC(EVP_sha256(), key.bytes().data(), key.bytes().size(), name.data(),
       name.size(), result.data(), &length);
  return result;
}
ObjectId Digest(base::span<const uint8_t> bytes) {
  ObjectId result{};
  SHA256(bytes.data(), bytes.size(), result.data());
  return result;
}
std::string ObjectName(const ObjectId& id) {
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string name;
  name.reserve(64);
  for (uint8_t byte : id) {
    name.push_back(kHex[byte >> 4]);
    name.push_back(kHex[byte & 15]);
  }
  return name;
}
bool ObjectRef::empty() const {
  return id == ObjectId{} && digest == ObjectId{};
}

FileStatus WrapKey(const SecretKey& wrapping_key,
                     const SecretKey& key,
                     base::span<const uint8_t> binding,
                     std::vector<uint8_t>* envelope) {
  if (binding.size() > kRecordChunkSize) {
    return FileStatus::kInvalid;
  }
  ObjectId id;
  const auto status = RandomId(&id);
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto type = ObjectType::kKeyEnvelope;
  const auto subkey = ExtentKey(wrapping_key, id, type);
  const auto cipher = crypto::aead::Seal(
      crypto::aead::AES_256_GCM_SIV, subkey.bytes(), key.bytes(),
      Nonce(type, 0), AdditionalData(type, binding, id, 0, 32));
  if (cipher.size() != 48) {
    return FileStatus::kIo;
  }
  envelope->assign(id.begin(), id.end());
  envelope->insert(envelope->end(), cipher.begin(), cipher.end());
  return FileStatus::kOk;
}

FileStatus UnwrapKey(const SecretKey& wrapping_key,
                       base::span<const uint8_t> envelope,
                       base::span<const uint8_t> binding,
                       SecretKey* key) {
  if (envelope.size() != 80 || binding.size() > kRecordChunkSize) {
    return FileStatus::kIntegrity;
  }
  ObjectId id;
  base::span(id).copy_from(envelope.first<32>());
  const auto type = ObjectType::kKeyEnvelope;
  const auto subkey = ExtentKey(wrapping_key, id, type);
  auto plaintext = crypto::aead::Open(
      crypto::aead::AES_256_GCM_SIV, subkey.bytes(), envelope.last<48>(),
      Nonce(type, 0), AdditionalData(type, binding, id, 0, 32));
  if (!plaintext) {
    return FileStatus::kIntegrity;
  }
  if (plaintext->size() != 32) {
    Cleanse(*plaintext);
    return FileStatus::kIntegrity;
  }
  *key = SecretKey(base::span(*plaintext).first<32>());
  Cleanse(*plaintext);
  return FileStatus::kOk;
}

ObjectDirectory::ObjectDirectory(base::FilePath path, base::File directory)
    : path_(std::move(path)), directory_(std::move(directory)) {}
ObjectDirectory::~ObjectDirectory() = default;

FileStatus ObjectDirectory::Open(const base::FilePath& path,
                                  bool create,
                                  bool exclusive_owner,
                                  std::unique_ptr<ObjectDirectory>* out) {
  base::File parent;
  base::Time asked;
  if (create || IsUnfinishedPlace(path)) {
    parent = base::File(HANDLE_EINTR(open(path.DirName().value().c_str(),
                                          O_PATH | O_DIRECTORY | O_CLOEXEC)));
    if (!parent.IsValid()) {
      return errno == ENOENT && !create ? FileStatus::kNotFound
                                        : FileStatus::kIo;
    }
  }
  if (create) {
    const auto status = MakeDirectory(parent.GetPlatformFile(),
                                      path.BaseName().value(), &asked);
    if (status != FileStatus::kOk) {
      return status;
    }
    if (const auto& fault = FaultOfNewDirectories()) {
      std::ignore = fault(PublishFence::kDirectoryMade, path);
    }
  }
  base::File directory;
  auto status = OpenDirectory(path, parent, exclusive_owner, &directory);
  if (status == FileStatus::kOk && create) {
    // After the lock: whoever had it can have completed a profile in there.
    status = CheckJustMade(parent.GetPlatformFile(),
                           directory.GetPlatformFile(), asked);
  }
  if (status != FileStatus::kOk) {
    return status;
  }
  out->reset(new ObjectDirectory(path, std::move(directory)));
  (*out)->parent_ = std::move(parent);
  (*out)->fault_ = FaultOfNewDirectories();
  return create ? (*out)->Fault(PublishFence::kProfileStarted, path)
                : FileStatus::kOk;
}

FileStatus ObjectDirectory::Child(const ObjectId& name,
                                   bool create,
                                   std::unique_ptr<ObjectDirectory>* out) {
  const std::string physical = ObjectName(name);
  if (create && mkdirat(directory_.GetPlatformFile(), physical.c_str(), 0700) !=
                    0) {
    return errno == EEXIST ? FileStatus::kExists : FileStatus::kIo;
  }
  base::File child;
  const auto opened = Patiently([&] {
    child = base::File(HANDLE_EINTR(openat(
        directory_.GetPlatformFile(), physical.c_str(),
        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)));
    if (child.IsValid()) {
      return FileStatus::kOk;
    }
    return errno == ENOENT ? FileStatus::kNotFound : ReadFailure(errno);
  });
  if (opened != FileStatus::kOk) {
    return opened;
  }
  struct stat st;
  if (fstat(child.GetPlatformFile(), &st) != 0 || st.st_uid != geteuid() ||
      (st.st_mode & 0077) != 0) {
    return FileStatus::kDenied;
  }
  auto result = std::unique_ptr<ObjectDirectory>(
      new ObjectDirectory(path_.AppendASCII(physical), std::move(child)));
  result->fault_ = fault_;
  result->read_fault_ = read_fault_;
  result->hurry_ = hurry_;
  result->steps_ = steps_;
  result->staging_limit_ = staging_limit_;
  *out = std::move(result);
  return FileStatus::kOk;
}

FileStatus ObjectDirectory::Fault(PublishFence fence,
                                   const base::FilePath& path) const {
  ++*steps_;
  return fault_ ? fault_(fence, path) : FileStatus::kOk;
}
// static
FileFault& ObjectDirectory::FaultOfNewDirectories() {
  static base::NoDestructor<FileFault> fault;
  return *fault;
}
// static
void ObjectDirectory::SetFaultOfNewDirectoriesForTesting(FileFault fault) {
  FaultOfNewDirectories() = std::move(fault);
}
void ObjectDirectory::SetFaultForTesting(FileFault fault) {
  fault_ = std::move(fault);
}

FileStatus ObjectDirectory::Seal(
    ObjectType type,
    const SecretKey& key,
    base::span<const uint8_t> binding,
    uint64_t index,
    base::span<const uint8_t, kRecordChunkSize> plaintext,
    ObjectRef* out) {
  if (binding.size() > kRecordChunkSize || type == ObjectType::kRoot) {
    return FileStatus::kInvalid;
  }
  ObjectRef ref;
  auto status = RandomId(&ref.id);
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto extent_key = ExtentKey(key, ref.id, type);
  const auto ciphertext = crypto::aead::Seal(
      crypto::aead::AES_256_GCM_SIV, extent_key.bytes(), plaintext,
      Nonce(type, index), AdditionalData(type, binding, ref.id, index));
  if (ciphertext.size() != kCipherSize) {
    return FileStatus::kIo;
  }
  ref.digest = Digest(ciphertext);
  const auto [staged, inserted] = staged_.try_emplace(ref.id);
  if (!inserted) {
    return FileStatus::kIo;
  }
  staged->second.sequence = next_sequence_++;
  staged->second.ciphertext.assign(ciphertext.begin(), ciphertext.end());
  staged_order_.emplace(staged->second.sequence, ref.id);
  staged_bytes_ += ciphertext.size();
  if (staged_bytes_ > staging_limit_) {
    status = WriteStaged();
    if (status == FileStatus::kOk) {
      status = Fault(PublishFence::kEarlyObjectsWritten, path_);
    }
    if (status != FileStatus::kOk) {
      // The caller never learns this ID. What others staged stays staged.
      Retire(ref.id);
      return status;
    }
  }
  *out = ref;
  return FileStatus::kOk;
}

void ObjectDirectory::Unstage(
    std::map<ObjectId, StagedObject>::iterator object) {
  staged_bytes_ -= object->second.ciphertext.size();
  staged_order_.erase(object->second.sequence);
  staged_.erase(object);
}

FileStatus ObjectDirectory::WriteStaged() {
  ObjectDirectory* const self = this;
  return WriteAllStaged(base::span_from_ref(self));
}

FileStatus ObjectDirectory::WriteAllStaged(
    base::span<ObjectDirectory* const> directories) {
  // Bounds the open descriptors, not the data: a batch is only about speed.
  constexpr size_t kBatch = 128;
  std::vector<BatchObject> batch;
  const auto write = [&] {
    const auto status = WriteBatch(batch);
    batch.clear();
    return status;
  };
  for (ObjectDirectory* directory : directories) {
    // A batch that is written changes this list.
    std::vector<ObjectId> ids;
    for (const auto& [sequence, id] : directory->staged_order_) {
      ids.push_back(id);
    }
    for (const auto& id : ids) {
      batch.emplace_back(directory, id, base::File());
      if (batch.size() == kBatch) {
        const auto status = write();
        if (status != FileStatus::kOk) {
          return status;
        }
      }
    }
  }
  return batch.empty() ? FileStatus::kOk : write();
}

FileStatus ObjectDirectory::CreateStaged(BatchObject& object,
                                         bool* no_descriptor) {
  *no_descriptor = false;
  const auto name = ObjectName(object.id);
  // This object's own torn file, and no other, may make way for it.
  if (torn_.contains(object.id)) {
    if (unlinkat(directory_.GetPlatformFile(), name.c_str(), 0) != 0 &&
        errno != ENOENT) {
      return WriteError();
    }
    torn_.erase(object.id);
  }
  // O_EXCL is also a collision detector: never write into another object.
  base::File file(HANDLE_EINTR(openat(
      directory_.GetPlatformFile(), name.c_str(),
      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)));
  if (!file.IsValid()) {
    *no_descriptor = errno == EMFILE || errno == ENFILE;
    return WriteError();
  }
  object.file = std::move(file);
  object.created = true;
  if (!object.file.WriteAndCheck(0, staged_.at(object.id).ciphertext)) {
    return WriteError();
  }
  const auto status = Fault(PublishFence::kObjectWritten, path_.AppendASCII(name));
  if (status == FileStatus::kOk) {
    // Only a hint, so that the flushes wait for one another's I/O. Each object
    // still gets its own flush, and that one reports every error.
    sync_file_range(object.file.GetPlatformFile(), 0, 0, SYNC_FILE_RANGE_WRITE);
  }
  return status;
}

FileStatus ObjectDirectory::WriteBatch(base::span<BatchObject> batch) {
  const auto status = [&] {
    auto open = batch.first(0u);
    const auto flush = [&] {
      const auto& last = *open.back().directory;
      auto result = last.Fault(PublishFence::kObjectBatchWritten, last.path_);
      for (auto& object : open) {
        if (result != FileStatus::kOk) {
          return result;
        }
        if (!object.file.Flush()) {
          return WriteError();
        }
        object.file.Close();
        result = object.directory->Fault(
            PublishFence::kObjectSynced,
            object.directory->path_.AppendASCII(ObjectName(object.id)));
      }
      return result;
    };
    size_t durable = 0;
    for (size_t i = 0; i < batch.size(); ++i) {
      bool no_descriptor = false;
      auto result = batch[i].directory->CreateStaged(batch[i], &no_descriptor);
      if (no_descriptor && i > durable) {
        // Make do with what the process has left: finish the open ones first.
        result = flush();
        durable = i;
        if (result == FileStatus::kOk) {
          result = batch[i].directory->CreateStaged(batch[i], &no_descriptor);
        }
      }
      if (result != FileStatus::kOk) {
        return result;
      }
      open = batch.subspan(durable, i + 1 - durable);
    }
    return flush();
  }();
  for (const auto& object : batch) {
    auto& directory = *object.directory;
    if (status == FileStatus::kOk) {
      directory.Unstage(directory.staged_.find(object.id));
    } else if (object.created &&
               unlinkat(directory.directory_.GetPlatformFile(),
                        ObjectName(object.id).c_str(), 0) != 0 &&
               errno != ENOENT) {
      // Torn or unflushed files go at once. Their ciphertext is still staged, so
      // accepted state stays complete and a later attempt writes whole files.
      directory.torn_.insert(object.id);
    }
  }
  return status;
}

void ObjectDirectory::Retire(const ObjectId& id) {
  const auto staged = staged_.find(id);
  const bool written = staged == staged_.end();
  const bool torn = torn_.erase(id);
  if (!written) {
    Unstage(staged);
  }
  if (written || torn) {
    obsolete_.insert(id);
  }
}

FileStatus ObjectDirectory::UnlinkObsolete() {
  ObjectDirectory* const self = this;
  return UnlinkAllObsolete(base::span_from_ref(self));
}

FileStatus ObjectDirectory::UnlinkAllObsolete(
    base::span<ObjectDirectory* const> directories) {
  for (ObjectDirectory* directory : directories) {
    if (directory->obsolete_.empty()) {
      continue;
    }
    for (const auto& id : directory->obsolete_) {
      if (unlinkat(directory->directory_.GetPlatformFile(),
                   ObjectName(id).c_str(), 0) != 0 &&
          errno != ENOENT) {
        return FileStatus::kIo;
      }
    }
    const auto status =
        directory->Fault(PublishFence::kObsoleteObjectsUnlinked, directory->path_);
    if (status != FileStatus::kOk) {
      return status;
    }
  }
  for (ObjectDirectory* directory : directories) {
    if (directory->obsolete_.empty()) {
      continue;
    }
    if (!directory->directory_.Flush()) {
      return FileStatus::kIo;
    }
    directory->obsolete_.clear();
    const auto status =
        directory->Fault(PublishFence::kObsoleteDirectorySynced, directory->path_);
    if (status != FileStatus::kOk) {
      return status;
    }
  }
  return FileStatus::kOk;
}

DiskSpace ObjectDirectory::FreeSpace() const {
  struct statvfs st;
  DiskSpace space;
  if (HANDLE_EINTR(fstatvfs(directory_.GetPlatformFile(), &st)) != 0) {
    return space;
  }
  // Some filesystems report no totals; zero free means nothing on those.
  if (st.f_blocks) {
    space.bytes = static_cast<uint64_t>(st.f_bavail) * st.f_frsize;
  }
  if (st.f_files) {
    space.files = st.f_favail;
  }
  return space;
}

void ObjectDirectory::DropStaged() {
  staged_.clear();
  staged_order_.clear();
  staged_bytes_ = 0;
  // Not unlinked: the published root may still name these.
  obsolete_.clear();
  torn_.clear();
}

FileStatus ObjectDirectory::Patiently(
    base::FunctionRef<FileStatus()> read) const {
  for (;;) {
    const auto status = read();
    if (status != FileStatus::kTryAgain || !hurry_ || *hurry_) {
      return status;
    }
    base::PlatformThread::Sleep(base::Milliseconds(20));
  }
}

FileStatus ObjectDirectory::ReadPhysical(const std::string& name,
                                          size_t maximum,
                                          std::vector<uint8_t>* out) const {
  return Patiently([&] { return TryReadPhysical(name, maximum, out); });
}

FileStatus ObjectDirectory::TryReadPhysical(const std::string& name,
                                             size_t maximum,
                                             std::vector<uint8_t>* out) const {
  if (const int error = read_fault_ ? read_fault_(path_.AppendASCII(name)) : 0) {
    return ReadFailure(error);
  }
  base::File file(HANDLE_EINTR(openat(directory_.GetPlatformFile(), name.c_str(),
                                    O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
                                        O_CLOEXEC)));
  if (!file.IsValid()) {
    return ReadFailure(errno);
  }
  // The physical layer admits regular ciphertext objects only. O_NONBLOCK
  // prevents a substituted FIFO/device from blocking before we can inspect it;
  // O_NOFOLLOW alone only excludes symlinks.
  struct stat st;
  if (fstat(file.GetPlatformFile(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return FileStatus::kIntegrity;
  }
  const auto length = file.GetLength();
  if (length < 0 || static_cast<uint64_t>(length) > maximum) {
    return FileStatus::kIntegrity;
  }
  out->resize(length);
  // A file that ends early leaves no error behind.
  errno = 0;
  return file.ReadAndCheck(0, *out) ? FileStatus::kOk : ReadFailure(errno);
}

FileStatus ObjectDirectory::Read(ObjectType type,
                                  const SecretKey& key,
                                  base::span<const uint8_t> binding,
                                  uint64_t index,
                                  const ObjectRef& ref,
                                  ObjectPage* out) const {
  if (type == ObjectType::kRoot || ref.empty() ||
      binding.size() > kRecordChunkSize) {
    return FileStatus::kInvalid;
  }
  std::vector<uint8_t> physical;
  base::span<const uint8_t> ciphertext;
  auto status = FileStatus::kOk;
  const auto staged = staged_.find(ref.id);
  if (staged != staged_.end()) {
    ciphertext = staged->second.ciphertext;
  } else {
    status = ReadPhysical(ObjectName(ref.id), kCipherSize, &physical);
    ciphertext = physical;
  }
  if (status == FileStatus::kTryAgain) {
    return status;
  }
  if (status != FileStatus::kOk || ciphertext.size() != kCipherSize ||
      Digest(ciphertext) != ref.digest) {
    return FileStatus::kIntegrity;
  }
  const auto extent_key = ExtentKey(key, ref.id, type);
  auto plaintext = crypto::aead::Open(
      crypto::aead::AES_256_GCM_SIV, extent_key.bytes(), ciphertext,
      Nonce(type, index), AdditionalData(type, binding, ref.id, index));
  if (!plaintext || plaintext->size() != kRecordChunkSize) {
    return FileStatus::kIntegrity;
  }
  base::span(*out).copy_from(*plaintext);
  Cleanse(*plaintext);
  return FileStatus::kOk;
}

FileStatus ObjectDirectory::Sync() {
  ObjectDirectory* const self = this;
  return SyncAll(base::span_from_ref(self));
}

FileStatus ObjectDirectory::SyncAll(
    base::span<ObjectDirectory* const> directories) {
  if (directories.empty()) {
    return FileStatus::kOk;
  }
  const auto& last = *directories.back();
  auto status = WriteAllStaged(directories);
  if (status == FileStatus::kOk) {
    status = last.Fault(PublishFence::kAllObjectsSynced, last.path_);
  }
  if (status != FileStatus::kOk) {
    return status;
  }
  for (ObjectDirectory* directory : directories) {
    if (!directory->directory_.Flush()) {
      return FileStatus::kIo;
    }
    status = directory->Fault(PublishFence::kObjectsDirectorySynced,
                              directory->path_);
    if (status != FileStatus::kOk) {
      return status;
    }
  }
  return last.Fault(PublishFence::kAllDirectoriesSynced, last.path_);
}

FileStatus ObjectDirectory::ReadBootstrap(std::vector<uint8_t>* out) const {
  std::vector<uint8_t> bytes;
  const auto status =
      ReadPhysical("root", kRootPrefix + kMaxBootstrap + kCipherSize, &bytes);
  ObjectId id;
  base::span<const uint8_t> ciphertext;
  return status == FileStatus::kOk ? ParseRoot(bytes, &id, out, &ciphertext)
                                   : status;
}

FileStatus ObjectDirectory::ReadRoot(const SecretKey& key,
                                      ObjectPage* page,
                                      std::vector<uint8_t>* bootstrap) const {
  std::vector<uint8_t> bytes;
  auto status =
      ReadPhysical("root", kRootPrefix + kMaxBootstrap + kCipherSize, &bytes);
  if (status != FileStatus::kOk) {
    return status;
  }
  ObjectId id;
  base::span<const uint8_t> ciphertext;
  status = ParseRoot(bytes, &id, bootstrap, &ciphertext);
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto extent_key = ExtentKey(key, id, ObjectType::kRoot);
  auto plaintext = crypto::aead::Open(
      crypto::aead::AES_256_GCM_SIV, extent_key.bytes(), ciphertext,
      Nonce(ObjectType::kRoot, 0),
      AdditionalData(ObjectType::kRoot, *bootstrap, id, 0));
  if (!plaintext || plaintext->size() != kRecordChunkSize) {
    return FileStatus::kIntegrity;
  }
  base::span(*page).copy_from(*plaintext);
  Cleanse(*plaintext);
  return FileStatus::kOk;
}

FileStatus ObjectDirectory::PublishRoot(
    const SecretKey& key,
    base::span<const uint8_t> bootstrap,
    base::span<const uint8_t, kRecordChunkSize> page) {
  if (bootstrap.size() > kMaxBootstrap) {
    return FileStatus::kInvalid;
  }
  ObjectId id;
  auto status = RandomId(&id);
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto name = ObjectName(id);
  const auto path = path_.AppendASCII(name);
  base::File file(HANDLE_EINTR(openat(directory_.GetPlatformFile(), name.c_str(),
                                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
                                        O_CLOEXEC,
                                    0600)));
  if (!file.IsValid()) {
    return FileStatus::kIo;
  }
  const auto extent_key = ExtentKey(key, id, ObjectType::kRoot);
  const auto ciphertext = crypto::aead::Seal(
      crypto::aead::AES_256_GCM_SIV, extent_key.bytes(), page,
      Nonce(ObjectType::kRoot, 0),
      AdditionalData(ObjectType::kRoot, bootstrap, id, 0));
  if (ciphertext.size() != kCipherSize) {
    return FileStatus::kIo;
  }
  std::vector<uint8_t> bytes(kMagic.begin(), kMagic.end());
  bytes.insert(bytes.end(), id.begin(), id.end());
  Append32(&bytes, bootstrap.size());
  bytes.insert(bytes.end(), bootstrap.begin(), bootstrap.end());
  bytes.insert(bytes.end(), ciphertext.begin(), ciphertext.end());
  bool renamed = false;
  status = [&] {
    if (!file.WriteAndCheck(0, bytes)) {
      return FileStatus::kIo;
    }
    auto result = Fault(PublishFence::kRootWritten, path);
    if (result != FileStatus::kOk) {
      return result;
    }
    if (!file.Flush()) {
      return FileStatus::kIo;
    }
    result = Fault(PublishFence::kRootSynced, path);
    if (result != FileStatus::kOk) {
      return result;
    }
    if (renameat(directory_.GetPlatformFile(), name.c_str(),
                 directory_.GetPlatformFile(), "root") != 0) {
      return FileStatus::kIo;
    }
    renamed = true;
    if (Fault(PublishFence::kRootRenamed, path_) != FileStatus::kOk ||
        !directory_.Flush() ||
        Fault(PublishFence::kRootDirectorySynced, path_) != FileStatus::kOk) {
      return FileStatus::kCommitUncertain;
    }
    return FileStatus::kOk;
  }();
  // Failed unpublished envelopes must not accumulate a named recovery history.
  if (!renamed) {
    if (unlinkat(directory_.GetPlatformFile(), name.c_str(), 0) != 0) {
      // A file server can rename and then answer with an error. If the file is not
      // here any more, it is the root.
      return errno == ENOENT ? FileStatus::kCommitUncertain : FileStatus::kIo;
    }
    if (!directory_.Flush()) {
      return FileStatus::kIo;
    }
  }
  return status;
}

FileStatus ObjectDirectory::Prune(const std::set<ObjectId>& live,
                                  const std::atomic<bool>* stop) {
  // openat(".") has an independent directory-stream offset; dup() would share
  // offsets and could make a second GC silently skip entries.
  const int copy = HANDLE_EINTR(openat(directory_.GetPlatformFile(), ".",
                                      O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (copy < 0) {
    return FileStatus::kIo;
  }
  DIR* stream = fdopendir(copy);
  if (!stream) {
    close(copy);
    return FileStatus::kIo;
  }
  auto status = FileStatus::kOk;
  for (;;) {
    if (stop && *stop) {
      status = FileStatus::kCancelled;
      break;
    }
    errno = 0;
    const auto* entry = readdir(stream);
    if (!entry) {
      if (errno != 0) {
        status = FileStatus::kIo;
      }
      break;
    }
    const std::string name(entry->d_name);
    if (name == "." || name == "..") {
      continue;
    }
    ObjectId id;
    struct stat st;
    if (!ParseId(name, &id) ||
        fstatat(directory_.GetPlatformFile(), name.c_str(), &st,
                AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
      status = FileStatus::kIntegrity;
      break;
    }
    if (!live.contains(id) && !obsolete_.contains(id) &&
        unlinkat(directory_.GetPlatformFile(), name.c_str(), 0) != 0) {
      status = FileStatus::kIo;
      break;
    }
  }
  closedir(stream);
  if (status != FileStatus::kOk) {
    return status;
  }
  status = Fault(PublishFence::kObsoleteObjectsUnlinked, path_);
  if (status != FileStatus::kOk) {
    return status;
  }
  if (!directory_.Flush()) {
    return FileStatus::kIo;
  }
  return Fault(PublishFence::kObsoleteDirectorySynced, path_);
}

ObjectUpdate::ObjectUpdate(ObjectDirectory& directory)
    : directory_(directory) {}

ObjectUpdate::~ObjectUpdate() {
  for (const auto& id : created_) {
    directory_.Retire(id);
  }
}

void ObjectUpdate::Created(const ObjectRef& ref) {
  created_.insert(ref.id);
}

void ObjectUpdate::Replaced(const ObjectRef& ref) {
  if (ref.empty()) {
    return;
  }
  if (created_.erase(ref.id)) {
    directory_.Retire(ref.id);
  } else {
    replaced_.push_back(ref.id);
  }
}

void ObjectUpdate::Accept() {
  for (const auto& id : replaced_) {
    directory_.Retire(id);
  }
  replaced_.clear();
  created_.clear();
}

void ObjectUpdate::AcceptInto(ObjectUpdate& outer) {
  outer.created_.merge(created_);
  for (const auto& id : replaced_) {
    outer.Replaced({.id = id});
  }
  replaced_.clear();
  created_.clear();
}

FileStatus ObjectDirectory::RemoveChild(const ObjectId& name) {
  // It can have become a file or a link, or have got other rights. Nobody reads it any
  // more, so that is no reason to keep it: the next unlock would find it without an owner.
  const std::string physical_name = ObjectName(name);
  struct stat st;
  if (fstatat(directory_.GetPlatformFile(), physical_name.c_str(), &st,
              AT_SYMLINK_NOFOLLOW) != 0) {
    return errno == ENOENT ? FileStatus::kOk : FileStatus::kIo;
  }
  const bool directory = S_ISDIR(st.st_mode);
  auto status = FileStatus::kOk;
  if (directory) {
    if (st.st_uid == geteuid() && (st.st_mode & 0777) != 0700 &&
        fchmodat(directory_.GetPlatformFile(), physical_name.c_str(), 0700, 0) != 0) {
      return FileStatus::kIo;
    }
    std::unique_ptr<ObjectDirectory> child;
    status = Child(name, false, &child);
    if (status == FileStatus::kOk) {
      status = child->Prune({});
    }
    if (status != FileStatus::kOk) {
      return status;
    }
  }
  const auto physical = path_.AppendASCII(physical_name);
  if (unlinkat(directory_.GetPlatformFile(), physical_name.c_str(),
               directory ? AT_REMOVEDIR : 0) != 0) {
    return FileStatus::kIo;
  }
  status = Fault(PublishFence::kRecordDirectoryUnlinked, physical);
  if (status != FileStatus::kOk || !directory_.Flush()) {
    return status == FileStatus::kOk ? FileStatus::kIo : status;
  }
  return Fault(PublishFence::kRecordDirectorySynced, physical);
}

FileStatus ObjectDirectory::SetAside(const ObjectId& name) {
  ObjectId other;
  const auto status = RandomId(&other);
  if (status != FileStatus::kOk) {
    return status;
  }
  return renameat(directory_.GetPlatformFile(), ObjectName(name).c_str(),
                  directory_.GetPlatformFile(), ObjectName(other).c_str()) == 0
             ? FileStatus::kOk
             : FileStatus::kIo;
}

FileStatus ObjectDirectory::CheckInPlace() const {
  struct stat held, here;
  if (!parent_.IsValid() || fstat(directory_.GetPlatformFile(), &held) != 0) {
    return FileStatus::kIo;
  }
  if (fstatat(parent_.GetPlatformFile(), path_.BaseName().value().c_str(),
              &here, AT_SYMLINK_NOFOLLOW) != 0) {
    return errno == ENOENT ? FileStatus::kNotFound : FileStatus::kIo;
  }
  return held.st_dev == here.st_dev && held.st_ino == here.st_ino
             ? FileStatus::kOk
             : FileStatus::kDenied;
}

FileStatus ObjectDirectory::MoveTo(const base::FilePath& path) {
  CHECK_EQ(path.DirName(), path_.DirName());
  auto status = Fault(PublishFence::kProfileComplete, path_);
  if (status == FileStatus::kOk) {
    status = CheckInPlace();
  }
  if (status != FileStatus::kOk) {
    return status == FileStatus::kNotFound ? FileStatus::kDenied : status;
  }
  const int above = parent_.GetPlatformFile();
  const auto from = path_.BaseName(), to = path.BaseName();
  if (syscall(SYS_renameat2, above, from.value().c_str(), above,
              to.value().c_str(), RENAME_NOREPLACE) != 0) {
    if (errno == EEXIST) {
      return FileStatus::kExists;
    }
    // Without this flag or call, rename() does the same as far as anything can
    // be lost: it refuses every place that is no directory or holds something.
    if ((errno != EINVAL && errno != ENOSYS) ||
        renameat(above, from.value().c_str(), above, to.value().c_str()) != 0) {
      return errno == ENOTEMPTY || errno == EEXIST || errno == ENOTDIR
                 ? FileStatus::kExists
                 : FileStatus::kIo;
    }
  }
  // From here on the profile is in its place, whatever fails.
  path_ = path;
  const base::File place = std::move(parent_);
  if (Fault(PublishFence::kProfileMoved, path_) != FileStatus::kOk) {
    return FileStatus::kCommitUncertain;
  }
  // The held handle only names the directory, it cannot flush it.
  base::File parent(HANDLE_EINTR(openat(place.GetPlatformFile(), ".",
                                        O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
  return parent.IsValid() && parent.Flush() ? FileStatus::kOk
                                            : FileStatus::kCommitUncertain;
}

// static
base::FilePath ObjectDirectory::UnfinishedPlace(const base::FilePath& path) {
  // A hash, because the name of |path| can be as long as a name may be.
  const auto hash = crypto::hash::Sha256(path.BaseName().value());
  return path.DirName().AppendASCII(
      std::string(kUnfinished) +
      base::ToLowerASCII(base::HexEncode(base::span(hash).first<16>())));
}

// static
bool ObjectDirectory::IsUnfinishedPlace(const base::FilePath& path) {
  return path.BaseName().value().starts_with(kUnfinished);
}

// static
FileStatus ObjectDirectory::RemoveUnfinished(const base::FilePath& path) {
  CHECK(IsUnfinishedPlace(path));
  std::unique_ptr<ObjectDirectory> left;
  auto status = Open(path, false, true, &left);
  if (status == FileStatus::kOk) {
    status = left->Fault(PublishFence::kUnfinishedLocked, path);
  }
  if (status != FileStatus::kOk) {
    return status;
  }
  // Another process can have completed and moved it between its opening and its
  // lock. Then this is a whole profile, and not here any more.
  status = left->RemoveUnfinished();
  return status == FileStatus::kDenied ? FileStatus::kBusy : status;
}

FileStatus ObjectDirectory::RemoveUnfinished() {
  auto status = CheckInPlace();
  if (status == FileStatus::kOk) {
    // First all of it, so that nothing goes if one thing is not from a creation.
    status = CheckUnfinished();
  }
  if (status == FileStatus::kOk) {
    status = CleanupRoot({});
  }
  if (status != FileStatus::kOk) {
    return status;
  }
  if (unlinkat(directory_.GetPlatformFile(), "root", 0) != 0 &&
      errno != ENOENT) {
    return FileStatus::kIo;
  }
  return unlinkat(parent_.GetPlatformFile(), path_.BaseName().value().c_str(),
                  AT_REMOVEDIR) == 0
             ? FileStatus::kOk
             : FileStatus::kIo;
}

FileStatus ObjectDirectory::CheckUnfinished() const {
  const int root = directory_.GetPlatformFile();
  size_t directories = 0;
  return ForEachName(root, [&](const std::string& name) {
    ObjectId id;
    struct stat st;
    if ((name != "root" && !ParseId(name, &id)) ||
        fstatat(root, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
      return FileStatus::kIntegrity;
    }
    if (!S_ISDIR(st.st_mode)) {
      return MayBeEnvelope(root, name) ? FileStatus::kOk
                                       : FileStatus::kIntegrity;
    }
    // The catalogue and what is private to the profile. Sites come later.
    if (name == "root" || ++directories > 2) {
      return FileStatus::kIntegrity;
    }
    const base::File child(HANDLE_EINTR(
        openat(root, name.c_str(),
               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)));
    if (!child.IsValid()) {
      return FileStatus::kIntegrity;
    }
    return ForEachName(child.GetPlatformFile(), [&](const std::string& object) {
      return ParseId(object, &id) &&
                     fstatat(child.GetPlatformFile(), object.c_str(), &st,
                             AT_SYMLINK_NOFOLLOW) == 0 &&
                     S_ISREG(st.st_mode) &&
                     static_cast<uint64_t>(st.st_size) <= kCipherSize
                 ? FileStatus::kOk
                 : FileStatus::kIntegrity;
    });
  });
}

FileStatus ObjectDirectory::CleanupRoot(
    const std::set<ObjectId>& live_directories,
    bool leave_strangers) {
  const int copy = HANDLE_EINTR(openat(directory_.GetPlatformFile(), ".",
                                      O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (copy < 0) {
    return FileStatus::kIo;
  }
  DIR* stream = fdopendir(copy);
  if (!stream) {
    close(copy);
    return FileStatus::kIo;
  }
  auto status = FileStatus::kOk;
  std::vector<ObjectId> obsolete;
  for (;;) {
    errno = 0;
    const auto* entry = readdir(stream);
    if (!entry) {
      if (errno) {
        status = FileStatus::kIo;
      }
      break;
    }
    const std::string name(entry->d_name);
    if (name == "." || name == ".." || name == "root") {
      continue;
    }
    ObjectId id;
    struct stat st;
    if (!ParseId(name, &id)) {
      status = FileStatus::kIntegrity;
      break;
    }
    // Whoever reads it finds out what has become of it, and whom that concerns.
    if (live_directories.contains(id)) {
      continue;
    }
    if (fstatat(directory_.GetPlatformFile(), name.c_str(), &st,
                AT_SYMLINK_NOFOLLOW) != 0) {
      status = FileStatus::kIntegrity;
      break;
    }
    if (S_ISDIR(st.st_mode)) {
      obsolete.push_back(id);
    } else if (S_ISREG(st.st_mode)) {
      if (unlinkat(directory_.GetPlatformFile(), name.c_str(), 0) != 0) {
        status = FileStatus::kIo;
        break;
      }
    } else {
      status = FileStatus::kIntegrity;
      break;
    }
  }
  closedir(stream);
  if (status != FileStatus::kOk) {
    return status;
  }
  for (const auto& id : obsolete) {
    status = RemoveChild(id);
    if (status != FileStatus::kOk &&
        !(leave_strangers && status == FileStatus::kIntegrity)) {
      return status;
    }
  }
  return directory_.Flush() ? FileStatus::kOk : FileStatus::kIo;
}

}  // namespace alloy::site_records
