// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "services/network/alloy_guard.h"

#include <limits>
#include <utility>

#include "base/alloy/storage_policy.h"
#include "base/check.h"
#include "base/containers/circular_deque.h"
#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/functional/callback.h"
#include "base/location.h"
#include "base/task/bind_post_task.h"
#include "net/base/alloy_guard_policy.h"
#include "net/base/registry_controlled_domains/registry_controlled_domain.h"
#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/strings/string_number_conversions.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "base/values.h"
#endif

namespace network {
namespace {
constexpr AlloyGuard::Annotation kCatalog[] = {
#include "services/network/alloy_annotation_catalog.inc"
};
}  // namespace

class AlloyGuard::BlockEventObserverState
    : public base::RefCountedThreadSafe<BlockEventObserverState> {
 public:
  BlockEventObserverState(
      scoped_refptr<base::SequencedTaskRunner> task_runner,
      BlockEventSource::Observer observer)
      : task_runner_(std::move(task_runner)), observer_(std::move(observer)) {
    CHECK(task_runner_);
  }

  void Enqueue(const Decision& denial,
               std::string_view endpoint,
               std::string_view source) {
    {
      base::AutoLock lock(lock_);
      if (!observer_)
        return;
      if (pending_.size() + delivering_ == kMaxInFlight) {
        if (dropped_since_last_delivery_ < std::numeric_limits<uint32_t>::max())
          ++dropped_since_last_delivery_;
        return;
      }
      pending_.push_back({denial.traffic_class, denial.reason,
                          std::string(endpoint), std::string(source)});
      if (delivery_scheduled_)
        return;
      delivery_scheduled_ = true;
    }
    PostDelivery();
  }

  void Clear() {
    // Release the callback outside the lock: its bound state may reenter.
    // Release the runner too, so a queued task cannot keep its own runner alive.
    BlockEventSource::Observer observer;
    scoped_refptr<base::SequencedTaskRunner> task_runner;
    {
      base::AutoLock lock(lock_);
      observer = std::move(observer_);
      task_runner = std::move(task_runner_);
      pending_.clear();
      dropped_since_last_delivery_ = 0;
    }
  }

 private:
  friend class base::RefCountedThreadSafe<BlockEventObserverState>;
  ~BlockEventObserverState() = default;

  void PostDelivery() {
    scoped_refptr<base::SequencedTaskRunner> task_runner;
    {
      base::AutoLock lock(lock_);
      task_runner = task_runner_;
    }
    if (task_runner &&
        !task_runner->PostTask(
            FROM_HERE,
            base::BindOnce(&BlockEventObserverState::Deliver, this))) {
      Clear();
    }
  }

  void Deliver() {
    BlockEventSource::Observer observer;
    scoped_refptr<base::SequencedTaskRunner> task_runner;
    BlockEvent event;
    {
      base::AutoLock lock(lock_);
      if (pending_.empty()) {
        delivery_scheduled_ = false;
        return;
      }
      event = std::move(pending_.front());
      pending_.pop_front();
      event.dropped_before = std::exchange(dropped_since_last_delivery_, 0);
      observer = observer_;
      task_runner = task_runner_;
      delivering_ = true;
    }
    observer.Run(std::move(event),
                 base::BindPostTask(
                     task_runner,
                     base::BindOnce(&BlockEventObserverState::Acknowledge,
                                    this)));
  }

  void Acknowledge() {
    {
      base::AutoLock lock(lock_);
      delivering_ = false;
      if (pending_.empty()) {
        delivery_scheduled_ = false;
        return;
      }
    }
    PostDelivery();
  }

  static constexpr size_t kMaxInFlight = 64;
  base::Lock lock_;
  scoped_refptr<base::SequencedTaskRunner> task_runner_ GUARDED_BY(lock_);
  BlockEventSource::Observer observer_ GUARDED_BY(lock_);
  base::circular_deque<BlockEvent> pending_ GUARDED_BY(lock_);
  uint32_t dropped_since_last_delivery_ GUARDED_BY(lock_) = 0;
  bool delivery_scheduled_ GUARDED_BY(lock_) = false;
  bool delivering_ GUARDED_BY(lock_) = false;
};

AlloyGuard::BlockEventSource::BlockEventSource() = default;
AlloyGuard::BlockEventSource::~BlockEventSource() {
  SetObserver(nullptr, {});
}

void AlloyGuard::BlockEventSource::SetObserver(
    scoped_refptr<base::SequencedTaskRunner> task_runner,
    Observer observer) {
  scoped_refptr<BlockEventObserverState> replacement;
  if (observer) {
    replacement = base::MakeRefCounted<BlockEventObserverState>(
        std::move(task_runner), std::move(observer));
  }
  scoped_refptr<BlockEventObserverState> previous;
  {
    base::AutoLock lock(lock_);
    previous = std::exchange(observer_, std::move(replacement));
  }
  if (previous)
    previous->Clear();
}

void AlloyGuard::BlockEventSource::Enqueue(const Decision& denial,
                                         std::string_view endpoint,
                                         std::string_view source) {
  scoped_refptr<BlockEventObserverState> observer;
  {
    base::AutoLock lock(lock_);
    observer = observer_;
  }
  if (observer)
    observer->Enqueue(denial, endpoint, source);
}

AlloyGuard::AlloyGuard([[maybe_unused]] RecordingMode recording_mode)
    : own_block_events_(base::MakeRefCounted<BlockEventSource>())
#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
      , recording_permitted_(recording_mode == RecordingMode::kPermitted),
      log_runner_(base::ThreadPool::CreateSequencedTaskRunner(
          {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
           base::TaskShutdownBehavior::BLOCK_SHUTDOWN}))
#endif
{}
AlloyGuard::~AlloyGuard() = default;

#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
void AlloyGuard::Configure(base::File log, Options options) {
  base::AutoLock lock(lock_);
  if (!recording_permitted_ || base::alloy::IsNoDiskProcess()) {
    log_.reset();
  } else {
    log_ = std::make_shared<base::File>(std::move(log));
  }
  options_ = options;
}
#endif

void AlloyGuard::SetOptions(Options options) {
  base::AutoLock lock(lock_);
  options_ = options;
}

void AlloyGuard::SetBlockEventObserver(
    scoped_refptr<base::SequencedTaskRunner> task_runner,
    BlockEventObserver observer) {
  if (!observer) {
    own_block_events_->SetObserver(nullptr, {});
    SetBlockEventSource(nullptr);
    return;
  }
  own_block_events_->SetObserver(
      std::move(task_runner),
      base::BindRepeating(
          [](const BlockEventObserver& deliver, BlockEvent event,
             base::OnceClosure acknowledge) {
            deliver.Run(std::move(event));
            std::move(acknowledge).Run();
          },
          std::move(observer)));
  SetBlockEventSource(own_block_events_);
}

void AlloyGuard::SetBlockEventSource(scoped_refptr<BlockEventSource> source) {
  scoped_refptr<BlockEventSource> previous;
  {
    base::AutoLock lock(lock_);
    previous = std::exchange(block_event_source_, std::move(source));
  }
}

bool AlloyGuard::SetParentalPolicy(ParentalPolicy policy) {
  if (!net::CanonicalizeAlloyGuardHosts(policy.denied_hosts))
    return false;
  base::flat_set<std::string> hosts(std::move(policy.denied_hosts));
  base::AutoLock lock(lock_);
  denied_classes_ = policy.denied_classes;
  denied_hosts_ = std::move(hosts);
  return true;
}

uint32_t AlloyGuard::ClassBit(TrafficClass traffic_class) {
  switch (traffic_class) {
    case TrafficClass::kPageLoad:
      return 1u << 0;
    case TrafficClass::kPageDownload:
      return 1u << 1;
    case TrafficClass::kServiceWorker:
      return 1u << 2;
    case TrafficClass::kWebSocket:
      return 1u << 3;
    case TrafficClass::kWebTransport:
      return 1u << 4;
    case TrafficClass::kWebRtc:
      return 1u << 5;
    case TrafficClass::kOnBehalfOfPage:
      return 1u << 6;
    case TrafficClass::kBrowserService:
      return 1u << 7;
    case TrafficClass::kUnannotated:
      return 1u << 8;
  }
  return 0;
}

base::span<const AlloyGuard::Annotation> AlloyGuard::Catalog() {
  return kCatalog;
}

AlloyGuard::Decision AlloyGuard::Classify(int hash) {
  std::string_view id = "unknown";
  for (const auto& row : kCatalog) {
    if (row.hash == hash) {
      id = row.id;
      break;
    }
  }
  return {false, id, net::ClassifyAlloyAnnotation(hash)};
}

std::string_view AlloyGuard::ClassName(TrafficClass category) {
  return net::AlloyTrafficClassName(category);
}

AlloyGuard::Decision AlloyGuard::DecideRequest(int hash,
                                            std::string_view endpoint,
                                            std::string_view source,
                                            int owner_hash) {
  Operation operation = Operation::kRequest;
  if (net::IsAlloyWorkerScriptLoad(hash)) {
    operation = Operation::kWorkerScript;
  } else if (net::IsAlloyDownloadContinuation(hash)) {
    operation = Operation::kDownloadContinuation;
  } else if (hash == Hash("dns_over_https") && owner_hash > 0) {
    operation = Operation::kOwnedDns;
  }
  return Decide(hash, endpoint, source, operation,
                owner_hash > 0 ? owner_hash : 0);
}

AlloyGuard::Decision AlloyGuard::DecideRequestFromFactory(
    int hash, std::string_view endpoint, std::string_view source,
    bool trusted_factory, int owner_hash) {
  if (net::IsAlloyAppPurposeAnnotation(hash) &&
      (!trusted_factory ||
       (net::IsAlloyAppDownloadOwner(hash) && owner_hash != hash))) {
    return Decide(hash, endpoint, source, Operation::kUntrustedAppRequest);
  }
  return DecideRequest(hash, endpoint, source, trusted_factory ? owner_hash : 0);
}

AlloyGuard::Decision AlloyGuard::Decide(int hash, std::string_view endpoint,
                                      std::string_view source,
                                      Operation operation, int owner_hash) {
  Decision result = Classify(hash);
  // Native DNS retains both labels: the transport never becomes a globally
  // allowed service, while permission and parental class come from its owner.
  if (operation == Operation::kOwnedDns) {
    const auto origin = Classify(owner_hash);
    result.originating_annotation_id = origin.annotation_id;
    result.traffic_class = origin.traffic_class;
  } else if (operation == Operation::kWorkerScript) {
    result.originating_annotation_id = Classify(owner_hash).annotation_id;
    if (net::IsAlloyPageWorkerOwner(owner_hash))
      result.traffic_class = TrafficClass::kPageLoad;
  } else if (operation == Operation::kDownloadContinuation) {
    const auto origin = Classify(owner_hash);
    result.originating_annotation_id = origin.annotation_id;
    result.traffic_class = net::IsAlloyPageDownloadOwner(owner_hash)
        ? TrafficClass::kPageDownload : origin.traffic_class;
  }
  scoped_refptr<BlockEventSource> observer;
  {
    base::AutoLock lock(lock_);
    result.reason = BaselineDenial(result, hash, operation, owner_hash);
    if (result.reason == BlockReason::kOther &&
        ParentalPolicyDenies(result.traffic_class, endpoint)) {
      result.reason = BlockReason::kParentalPolicyDenied;
    }
    result.allowed = result.reason == BlockReason::kOther;
    if (!result.allowed)
      observer = block_event_source_;
#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
    if (!result.allowed && recording_permitted_ &&
        !base::alloy::IsNoDiskProcess()) {
      base::DictValue row;
      row.Set("time", base::Time::Now().InMillisecondsFSinceUnixEpoch());
      row.Set("annotation_id", result.annotation_id);
      row.Set("annotation_hash", hash);
      if (operation == Operation::kWorkerScript ||
          operation == Operation::kOwnedDns ||
          operation == Operation::kDownloadContinuation) {
        row.Set("originating_annotation_id", result.originating_annotation_id);
        row.Set("originating_annotation_hash", owner_hash);
      }
      row.Set("class", ClassName(result.traffic_class));
      row.Set("endpoint", endpoint);
      row.Set("entry_point", source);
      std::string json;
      CHECK(base::JSONWriter::Write(row, &json));
      json += '\n';
      if (log_ && log_->IsValid()) {
        log_runner_->PostTask(FROM_HERE, base::BindOnce(
            [](std::shared_ptr<base::File> file, std::string line) {
              CHECK(file->WriteAtCurrentPosAndCheck(base::as_byte_span(line)))
                  << "Cannot persist Alloy guard denial";
            }, log_, std::move(json)));
      } else {
        LOG(ERROR) << "Alloy guard has no log descriptor: " << json;
      }
    }
#endif
  }
  if (observer)
    observer->Enqueue(result, endpoint, source);
  return result;
}

AlloyGuard::BlockReason AlloyGuard::BaselineDenial(const Decision& result,
                                                  int hash,
                                                  Operation operation,
                                                  int owner_hash) const {
  switch (result.traffic_class) {
    case TrafficClass::kPageLoad:
    case TrafficClass::kPageDownload:
    case TrafficClass::kServiceWorker:
    case TrafficClass::kWebSocket:
    case TrafficClass::kWebTransport:
    case TrafficClass::kWebRtc:
      break;
    case TrafficClass::kOnBehalfOfPage: {
      const auto policy_id = operation == Operation::kOwnedDns
          ? result.originating_annotation_id : result.annotation_id;
      const bool enabled =
          (policy_id == "favicon_loader" && options_.favicons) ||
          (policy_id == "open_search" && options_.open_search) ||
          (policy_id == "alloy_dns_prefetch" && options_.dns_prefetch) ||
           ((policy_id == "predictive_preconnect" ||
             policy_id == "search_engine_preconnect" ||
              policy_id == "network_hints_preconnect") && options_.preconnect);
      if (!enabled)
        return BlockReason::kTrafficToggleOff;
      break;
    }
    case TrafficClass::kBrowserService: {
      const bool reviewed_app_traffic =
          (operation == Operation::kRequest &&
           net::IsAlloyAppPurposeAnnotation(hash)) ||
          (operation == Operation::kOwnedDns &&
           net::IsAlloyAppPurposeAnnotation(owner_hash)) ||
          (operation == Operation::kDownloadContinuation &&
           net::IsAlloyAppDownloadOwner(owner_hash));
      if (!reviewed_app_traffic)
        return operation == Operation::kUntrustedAppRequest
                   ? BlockReason::kBypassClosed
                   : BlockReason::kGuardClassDenied;
      break;
    }
    case TrafficClass::kUnannotated:
      return BlockReason::kUnannotatedDenied;
    default:
      return BlockReason::kGuardClassDenied;
  }
  if ((operation == Operation::kStandaloneDns && !options_.dns_prefetch) ||
      (operation == Operation::kPreconnect && !options_.preconnect)) {
    return BlockReason::kTrafficToggleOff;
  }
  // A capability cannot be relabelled by a child to escape its owner's class.
  if (operation == Operation::kOwnedDns) {
    if (owner_hash <= 0 ||
        (hash != Hash("alloy_native_dns") && hash != Hash("dns_over_https"))) {
      return BlockReason::kBypassClosed;
    }
  } else if (operation == Operation::kWorkerScript) {
    if (!net::IsAlloyWorkerScriptLoad(hash) ||
        !net::IsAlloyPageWorkerOwner(owner_hash)) {
      return BlockReason::kBypassClosed;
    }
  } else if (operation == Operation::kDownloadContinuation) {
    if (!net::IsAlloyDownloadContinuation(hash) ||
        (!net::IsAlloyPageDownloadOwner(owner_hash) &&
         !net::IsAlloyAppDownloadOwner(owner_hash))) {
      return BlockReason::kBypassClosed;
    }
  } else if (owner_hash &&
             (net::ClassifyAlloyAnnotation(owner_hash) != result.traffic_class ||
              (owner_hash != hash &&
               result.traffic_class != TrafficClass::kWebRtc))) {
    return BlockReason::kBypassClosed;
  }
  return BlockReason::kOther;
}

bool AlloyGuard::ParentalPolicyDenies(TrafficClass traffic_class,
                                     std::string_view endpoint) const {
  if (denied_classes_ & ClassBit(traffic_class))
    return true;
  if (denied_hosts_.empty())
    return false;
  const std::string host = net::AlloyGuardEndpointHost(endpoint);
  if (denied_hosts_.contains(host))
    return true;
  return denied_hosts_.contains(
      net::registry_controlled_domains::GetDomainAndRegistry(
          host, net::registry_controlled_domains::INCLUDE_PRIVATE_REGISTRIES));
}
}  // namespace network
