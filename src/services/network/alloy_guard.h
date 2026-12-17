// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef SERVICES_NETWORK_ALLOY_GUARD_H_
#define SERVICES_NETWORK_ALLOY_GUARD_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "base/containers/flat_set.h"
#include "base/containers/span.h"
#include "base/functional/callback_forward.h"
#include "base/memory/ref_counted.h"
#include "base/synchronization/lock.h"
#include "base/task/sequenced_task_runner.h"
#include "net/base/alloy_traffic_class.h"
#include "services/network/alloy_buildflags.h"

#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
#include <memory>
#include "base/files/file.h"
#endif

namespace network {

// One policy owner per NetworkContext; children retain it, never a cached allow.
// Classification is independent of permission so later parental policy can
// deny a class (for example WebRTC) without reconstructing call-site semantics.
class AlloyGuard : public base::RefCountedThreadSafe<AlloyGuard> {
 public:
  using TrafficClass = net::AlloyTrafficClass;
  enum class BlockReason {
    // Stable values in the browser-side Guard observer transport.
    kGuardClassDenied = 0,
    kTrafficToggleOff = 1,
    kParentalPolicyDenied = 2,
    kUnannotatedDenied = 3,
    kBypassClosed = 4,
    kOther = 5,
  };
  enum class Operation {
    kRequest, kStandaloneDns, kPreconnect, kOwnedDns, kDownloadContinuation,
    kWorkerScript, kUntrustedAppRequest
  };
  struct Options {
    bool favicons = true;
    bool open_search = false;
    bool dns_prefetch = false;
    bool preconnect = false;
  };
  struct ParentalPolicy {
    uint32_t denied_classes = 0;
    std::vector<std::string> denied_hosts;
  };
  struct Decision {
    bool allowed;
    std::string_view annotation_id;
    TrafficClass traffic_class;
    std::string_view originating_annotation_id;
    BlockReason reason = BlockReason::kOther;
  };
  struct BlockEvent {
    TrafficClass traffic_class;
    BlockReason reason;
    std::string url_or_host;
    std::string entry_point;
    uint32_t dropped_before = 0;
  };
  using BlockEventObserver = base::RepeatingCallback<void(BlockEvent)>;
  class BlockEventSource;
  struct Annotation { int hash; std::string_view id; };

  enum class RecordingMode { kPermitted, kForbidden };
  explicit AlloyGuard(RecordingMode recording_mode = RecordingMode::kPermitted);
#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
  // The browser opens an append-only log before passing the FD into the
  // sandbox. A network child never opens a filesystem path or gains directory
  // access just to log a denial.
  void Configure(base::File log, Options options);
#endif
  void SetOptions(Options options);
  // Invalid entries refuse the entire update and preserve the previous policy.
  bool SetParentalPolicy(ParentalPolicy policy);
  // Replace the observer or clear it with an empty callback. Deliveries run
  // asynchronously on the supplied sequence; clearing discards queued events.
  // A callback already claimed by that sequence may finish.
  void SetBlockEventObserver(
      scoped_refptr<base::SequencedTaskRunner> task_runner,
      BlockEventObserver observer);
  // A profile shares one source across its NetworkContexts and generations.
  // Changing a context's source does not unbind the other contexts.
  void SetBlockEventSource(scoped_refptr<BlockEventSource> source);
  Decision Decide(int annotation_hash, std::string_view endpoint,
                  std::string_view source,
                  Operation operation = Operation::kRequest,
                  int owner_annotation_hash = 0);
  // Shared request-boundary dispatch: factories, URLRequest and transactions
  // must not independently interpret transport/continuation ownership.
  Decision DecideRequest(int annotation_hash, std::string_view endpoint,
                         std::string_view source,
                         int owner_annotation_hash = 0);
  // A renderer can supply the transport annotation. Only a browser-owned
  // factory can originate a reviewed app-purpose request.
  Decision DecideRequestFromFactory(int annotation_hash,
                                    std::string_view endpoint,
                                    std::string_view source,
                                    bool trusted_factory,
                                    int owner_annotation_hash);

  static constexpr int Hash(std::string_view id) {
    return net::AlloyAnnotationHash(id);
  }
  static Decision Classify(int hash);
  static uint32_t ClassBit(TrafficClass traffic_class);
  static std::string_view ClassName(TrafficClass traffic_class);
  static base::span<const Annotation> Catalog();

 private:
  class BlockEventObserverState;
  friend class base::RefCountedThreadSafe<AlloyGuard>;
  ~AlloyGuard();
  BlockReason BaselineDenial(const Decision& result,
                             int annotation_hash,
                             Operation operation,
                             int owner_annotation_hash) const
      EXCLUSIVE_LOCKS_REQUIRED(lock_);
  bool ParentalPolicyDenies(TrafficClass traffic_class,
                            std::string_view endpoint) const
      EXCLUSIVE_LOCKS_REQUIRED(lock_);

  base::Lock lock_;
  Options options_ GUARDED_BY(lock_);
  uint32_t denied_classes_ GUARDED_BY(lock_) = 0;
  base::flat_set<std::string> denied_hosts_ GUARDED_BY(lock_);
  scoped_refptr<BlockEventSource> block_event_source_ GUARDED_BY(lock_);
  scoped_refptr<BlockEventSource> own_block_events_;
#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
  const bool recording_permitted_;
  std::shared_ptr<base::File> log_ GUARDED_BY(lock_);
  const scoped_refptr<base::SequencedTaskRunner> log_runner_;
#endif
};

class AlloyGuard::BlockEventSource
    : public base::RefCountedThreadSafe<BlockEventSource> {
 public:
  // Acknowledge after the final consumer returns. Until then the event counts
  // against the shared 64-event limit, even across an IPC boundary.
  using Observer = base::RepeatingCallback<void(BlockEvent, base::OnceClosure)>;
  BlockEventSource();
  void SetObserver(scoped_refptr<base::SequencedTaskRunner> task_runner,
                   Observer observer);

 private:
  friend class AlloyGuard;
  friend class base::RefCountedThreadSafe<BlockEventSource>;
  ~BlockEventSource();
  void Enqueue(const Decision& denial,
               std::string_view endpoint,
               std::string_view source);

  base::Lock lock_;
  scoped_refptr<BlockEventObserverState> observer_ GUARDED_BY(lock_);
};

}  // namespace network
#endif  // SERVICES_NETWORK_ALLOY_GUARD_H_
