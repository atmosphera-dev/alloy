// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/public/browser/alloy_site_retirement.h"

#include <limits>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "base/barrier_closure.h"
#include "base/functional/bind.h"
#include "base/task/bind_post_task.h"
#include "base/memory/ref_counted.h"
#include "base/memory/weak_ptr.h"
#include "base/supports_user_data.h"
#include "base/task/single_thread_task_runner.h"
#include "components/services/storage/privileged/mojom/indexed_db_control.mojom.h"
#include "components/services/storage/public/mojom/local_storage_control.mojom.h"
#include "components/services/storage/public/mojom/session_storage_control.mojom.h"
#include "content/browser/browser_context_impl.h"
#include "content/browser/dom_storage/dom_storage_context_wrapper.h"
#include "content/browser/notifications/platform_notification_context_impl.h"
#include "content/browser/media/cdm_storage_manager.h"
#include "media/media_buildflags.h"
#include "components/download/public/common/download_item_impl.h"
#include "content/public/browser/download_manager.h"
#include "content/browser/renderer_host/frame_tree.h"
#include "content/browser/renderer_host/frame_tree_node.h"
#include "content/browser/renderer_host/render_frame_host_impl.h"
#include "content/browser/preloading/prerender/prerender_metrics.h"
#include "content/browser/preloading/prerender/prerender_final_status.h"
#include "content/browser/storage_partition_impl.h"
#include "content/browser/web_contents/web_contents_impl.h"
#include "content/browser/worker_host/dedicated_worker_host.h"
#include "content/browser/worker_host/dedicated_worker_service_impl.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/browser_task_traits.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/browsing_data_filter_builder.h"
#include "content/public/browser/browsing_data_remover.h"
#include "net/base/alloy_network_record_target.h"
#include "net/base/alloy_traffic_class.h"
#include "services/network/public/cpp/alloy_retirement_target.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "storage/browser/quota/quota_manager.h"
#include "content/public/browser/permission_controller_delegate.h"
#include "content/public/browser/dedicated_worker_service.h"
#include "content/public/browser/shared_worker_service.h"
#include "content/public/browser/service_worker_context.h"
#include "content/public/browser/storage_usage_info.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/alloy_document_state.h"

namespace content {
namespace {
// Tells a retirement that its context has ended, since a service that ends with it can
// keep the reply it owes, and the lock waits for the retirement.
class ContextWatch final : public base::SupportsUserData::Data {
 public:
  static void Add(BrowserContext& context, const void* owner, base::OnceClosure ended) {
    context.SetUserData(owner, std::make_unique<ContextWatch>(std::move(ended)));
  }
  explicit ContextWatch(base::OnceClosure ended) : ended_(std::move(ended)) {}
  ~ContextWatch() override { std::move(ended_).Run(); }
 private:
  base::OnceClosure ended_;
};

class FirstPartyStoresRetirement final : public BrowsingDataRemover::Observer {
 public:
  FirstPartyStoresRetirement(BrowserContext* context, net::AlloyNetworkRecordTarget target,
                             base::OnceCallback<void(bool)> done)
      : context_(context->GetWeakPtr()), target_(std::move(target)), done_(std::move(done)) {}
  void Start(BrowserContext* context) {
    ContextWatch::Add(*context, this, base::BindOnce(
        &FirstPartyStoresRetirement::ContextEnded, weak_factory_.GetWeakPtr()));
    context->ForEachLoadedStoragePartition([&](StoragePartition* partition) {
      partitions_.push_back(partition->GetConfig());
      auto* impl = static_cast<StoragePartitionImpl*>(partition);
#if BUILDFLAG(ENABLE_LIBRARY_CDMS)
      if (auto* cdm = static_cast<CdmStorageManager*>(impl->GetCdmStorageDataModel())) {
        ++pending_;
        cdm->RetireAlloyRecord(target_, Reply());
      }
#endif
      if (auto* notifications = impl->GetPlatformNotificationContext()) {
        ++pending_;
        notifications->RetireAlloyRecord(target_, base::BindOnce(
            [](base::OnceCallback<void(bool)> reply, bool success, size_t) {
              std::move(reply).Run(success);
            }, Reply()));
      }
      impl->ForEachNetworkContext([&](network::mojom::NetworkContext* network,
                                     cert_verifier::mojom::CertVerifierServiceUpdater*) {
        ++pending_;
        network->RetireAlloyRecordData(network::ToAlloyRetirementTarget(target_), mojo::WrapCallbackWithDefaultInvokeIfNotRun(
            base::BindOnce(&FirstPartyStoresRetirement::NativeDone,
                           weak_factory_.GetWeakPtr()), false));
      });
      auto* dom = impl->GetDOMStorageContext();
      ++pending_;
      dom->GetLocalStorageControl()->GetUsage(mojo::WrapCallbackWithDropHandler(
          base::BindOnce([](base::WeakPtr<FirstPartyStoresRetirement> self,
                            scoped_refptr<DOMStorageContextWrapper> dom,
                            std::vector<storage::mojom::StorageUsageInfoPtr> entries) {
            if (!self) return;
            for (const auto& entry : entries) if (self->Owns(entry->storage_key)) {
              ++self->pending_;
              dom->GetLocalStorageControl()->RetireStorage(entry->storage_key,
                  mojo::WrapCallbackWithDefaultInvokeIfNotRun(
                      base::BindOnce(&FirstPartyStoresRetirement::NativeDone, self), false));
            }
            self->NativeDone(true);
          }, weak_factory_.GetWeakPtr(), base::WrapRefCounted(dom)),
          base::BindOnce(&FirstPartyStoresRetirement::NativeDone,
                         weak_factory_.GetWeakPtr(), false)));
      ++pending_;
      dom->GetSessionStorageControl()->GetUsage(mojo::WrapCallbackWithDropHandler(
          base::BindOnce([](base::WeakPtr<FirstPartyStoresRetirement> self,
                            scoped_refptr<DOMStorageContextWrapper> dom,
                            std::vector<storage::mojom::SessionStorageUsageInfoPtr> entries) {
            if (!self) return;
            std::set<blink::StorageKey> keys;
            for (const auto& entry : entries) if (self->Owns(entry->storage_key))
              keys.insert(entry->storage_key);
            for (const auto& key : keys) {
              ++self->pending_;
              dom->GetSessionStorageControl()->RetireStorage(key,
                  mojo::WrapCallbackWithDefaultInvokeIfNotRun(
                      base::BindOnce(&FirstPartyStoresRetirement::NativeDone, self), false));
            }
            self->NativeDone(true);
          }, weak_factory_.GetWeakPtr(), base::WrapRefCounted(dom)),
          base::BindOnce(&FirstPartyStoresRetirement::NativeDone,
                         weak_factory_.GetWeakPtr(), false)));
      // The ordinary ClearData path drops quota-client error statuses. R13
      // instead checks the actual force-close/delete result for every bucket.
      ++pending_;
      scoped_refptr<storage::QuotaManager> quota = impl->GetQuotaManager();
      auto remove_buckets = base::BindPostTask(GetIOThreadTaskRunner({}), base::BindOnce(
          [](scoped_refptr<storage::QuotaManager> quota,
             net::AlloyNetworkRecordTarget target, base::OnceCallback<void(bool)> done) {
            quota->GetBucketsModifiedBetween(base::Time(), base::Time::Max(),
                base::BindOnce([](scoped_refptr<storage::QuotaManager> quota,
                                  net::AlloyNetworkRecordTarget target,
                                  base::OnceCallback<void(bool)> done,
                                  const std::set<storage::BucketLocator>& buckets) {
                  std::vector<storage::BucketLocator> owned;
                  for (const auto& bucket : buckets)
                    if (target.Owns(bucket.storage_key.origin())) owned.push_back(bucket);
                  auto success = std::make_shared<bool>(true);
                  auto removed = base::BarrierClosure(owned.size(), base::BindOnce(
                      [](std::shared_ptr<bool> success, base::OnceCallback<void(bool)> done) {
                        std::move(done).Run(*success);
                      }, success, std::move(done)));
                  for (const auto& bucket : owned) quota->DeleteBucketData(bucket,
                      storage::AllQuotaClientTypes(), base::BindOnce(
                          [](std::shared_ptr<bool> success, base::OnceClosure removed,
                             blink::mojom::QuotaStatusCode status) {
                            *success = *success && status == blink::mojom::QuotaStatusCode::kOk;
                            std::move(removed).Run();
                          }, success, removed));
                }, quota, target, std::move(done)));
          }, quota, target_, Reply()));
      // A closed page can still have a request for its bucket on the IndexedDB pipe.
      // The answer on the same pipe proves that the quota manager was asked before
      // the list below is made, so no bucket is created after it.
      impl->GetIndexedDBControl().ForceClose(storage::BucketId(std::numeric_limits<int64_t>::max()),
          mojo::WrapCallbackWithDefaultInvokeIfNotRun(std::move(remove_buckets)));
    });
    NativeDone(true);
  }
  bool Owns(const blink::StorageKey& key) const {
    return target_.Owns(key.origin());
  }
  base::OnceCallback<void(bool)> Reply() {
    return base::BindPostTask(GetUIThreadTaskRunner({}), base::BindOnce(
        &FirstPartyStoresRetirement::NativeDone, weak_factory_.GetWeakPtr()));
  }
  void ContextEnded() {
    if (!finishing_) success_ = false;
    weak_factory_.InvalidateWeakPtrs();
    FinishSoon();
  }
  void NativeDone(bool success) {
    success_ = success_ && success;
    if (--pending_) return;
    auto* context = LivingAlloyContext(context_);
    if (!context) return;  // ContextEnded() is next.
    remaining_ = partitions_.size();
    if (!remaining_) { FinishSoon(); return; }
    remover_ = context->GetBrowsingDataRemover();
    remover_->AddObserver(this);
    for (const auto& partition : partitions_) {
      auto filter = Filter(*context);
      if (!partition.is_default()) filter->SetStoragePartitionConfig(partition);
      const uint64_t downloads = target_.Match(
          [&](const std::string&) -> uint64_t {
            return partition.is_default() ? BrowsingDataRemover::DATA_TYPE_DOWNLOADS : 0;
          },
          [&]() -> uint64_t {
            if (partition.is_default()) RemoveDownloadEntries(*context);
            return 0;
          });
      remover_->RemoveWithFilterAndReply(base::Time(), base::Time::Max(),
          BrowsingDataRemover::DATA_TYPE_DOM_STORAGE |
              BrowsingDataRemover::DATA_TYPE_CACHE | downloads,
          BrowsingDataRemover::ORIGIN_TYPE_UNPROTECTED_WEB |
              BrowsingDataRemover::ORIGIN_TYPE_PROTECTED_WEB,
          std::move(filter), this);
    }
  }
  std::unique_ptr<BrowsingDataFilterBuilder> Filter(BrowserContext& context) const {
    return target_.Match(
        [](const std::string& domain) {
          auto filter = BrowsingDataFilterBuilder::Create(BrowsingDataFilterBuilder::Mode::kDelete);
          filter->AddRegisterableDomain(domain);
          return filter;
        },
        [&] {
          // Everything but what pages of the app itself have.
          auto filter = BrowsingDataFilterBuilder::Create(BrowsingDataFilterBuilder::Mode::kPreserve);
          for (const auto& page : WebContentsImpl::GetAllWebContents()) {
            if (page->GetBrowserContext() != &context) continue;
            page->ForEachRenderFrameHost([&](RenderFrameHost* frame) {
              const auto& origin = frame->GetLastCommittedOrigin();
              if (!origin.opaque() && !target_.Owns(origin)) filter->AddOrigin(origin);
            });
          }
          return filter;
        });
  }
  // As Chromium does it for one site, which ends no download that runs and deletes no
  // finished file. A download of the app itself keeps its entry, or it could not go on.
  void RemoveDownloadEntries(BrowserContext& context) const {
    DownloadManager::DownloadVector entries;
    context.GetDownloadManager()->GetAllDownloads(&entries);
    for (const auto& entry : entries) {
      auto* item = static_cast<download::DownloadItemImpl*>(entry.get());
      if (item->GetState() != download::DownloadItem::IN_PROGRESS &&
          !net::IsAlloyAppDownloadOwner(item->alloy_download_owner()) &&
          target_.Owns(url::Origin::Create(item->GetURL())))
        item->Remove();
    }
  }
  // Also comes, with a failure, from the remover's destructor.
  void OnBrowsingDataRemoverDone(uint64_t failed_data_types) override {
    success_ = success_ && failed_data_types == 0;
    if (--remaining_) return;
    std::exchange(remover_, nullptr)->RemoveObserver(this);
    FinishSoon();
  }
  void FinishSoon() {
    // Keep completion asynchronous even for a context with no loaded stores.
    // This also keeps a native synchronous reply from deleting our traversal.
    // A context that ends can say so twice, by its watch and by its remover.
    if (std::exchange(finishing_, true)) return;
    GetUIThreadTaskRunner({})->PostTask(FROM_HERE, base::BindOnce(
        &FirstPartyStoresRetirement::Finish, base::Unretained(this)));
  }
  void Finish() {
    weak_factory_.InvalidateWeakPtrs();
    if (context_) context_->RemoveUserData(this);
    auto done = std::move(done_);
    const bool success = success_;
    delete this;
    std::move(done).Run(success);
  }
 private:
  const base::WeakPtr<BrowserContext> context_;
  raw_ptr<BrowsingDataRemover> remover_ = nullptr;
  const net::AlloyNetworkRecordTarget target_;
  base::OnceCallback<void(bool)> done_;
  std::vector<StoragePartitionConfig> partitions_;
  size_t pending_ = 1;
  size_t remaining_ = 0;
  bool success_ = true, finishing_ = false;
  base::WeakPtrFactory<FirstPartyStoresRetirement> weak_factory_{this};
};

class Retirement;
class PageWatch final : public WebContentsObserver {
 public:
  PageWatch(WebContents* contents, Retirement* owner);
  void RenderFrameDeleted(RenderFrameHost* frame) override;
  void WebContentsDestroyed() override;
 private:
  const raw_ptr<Retirement> owner_;
};

class PartitionWatch final : public DedicatedWorkerService::Observer,
                             public SharedWorkerService::Observer {
 public:
  PartitionWatch(StoragePartition* partition, Retirement* owner);
  ~PartitionWatch() override;
  void OnWorkerCreated(const blink::DedicatedWorkerToken&, ChildProcessId,
                       const url::Origin&, DedicatedWorkerCreator) override;
  void OnBeforeWorkerDestroyed(const blink::DedicatedWorkerToken&, DedicatedWorkerCreator) override;
  void OnFinalResponseURLDetermined(const blink::DedicatedWorkerToken&, const GURL&) override {}
  void OnFinalResponseURLDetermined(const blink::SharedWorkerToken&, const GURL&) override {}
  void OnWorkerCreated(const blink::SharedWorkerToken&, ChildProcessId, const url::Origin&,
                       const base::UnguessableToken&) override;
  void OnBeforeWorkerDestroyed(const blink::SharedWorkerToken&) override {}
  void OnClientAdded(const blink::SharedWorkerToken&, GlobalRenderFrameHostId) override {}
  void OnClientRemoved(const blink::SharedWorkerToken&, GlobalRenderFrameHostId) override {}
  void StopShared();
  std::set<blink::DedicatedWorkerToken> dedicated;
 private:
  const base::WeakPtr<StoragePartitionImpl> partition_;
  const raw_ptr<Retirement> owner_;
  std::vector<blink::SharedWorkerToken> shared_;
  void TerminateShared(const blink::SharedWorkerToken& token, bool defer);
  bool stopping_ = false;
};

class Retirement final : public base::RefCounted<Retirement> {
 public:
  enum class Permissions { kRevoke, kKeep };
  Retirement(base::RepeatingCallback<bool(const url::Origin&)> owns,
             base::RepeatingCallback<void(WebContents*)> close,
             base::OnceCallback<void(bool, base::OnceClosure)> done, Permissions permissions)
      : owns_(std::move(owns)), close_(std::move(close)), done_(std::move(done)),
        permissions_(permissions) {}
  bool Owns(const url::Origin& origin) const { return !origin.opaque() && owns_.Run(origin); }
  void Prepare(BrowserContext* context) {
    for (const auto& entry : WebContentsImpl::GetAllWebContents()) {
      auto* page = entry.get();
      if (page->GetBrowserContext() != context) continue;
      pages_.push_back(std::make_unique<PageWatch>(page, this));
      page->ForEachRenderFrameHost([&](RenderFrameHost* frame) {
        if (Owns(frame->GetLastCommittedOrigin())) {
          frames_.insert(frame->GetGlobalId()); targets_.push_back(frame->GetGlobalId());
          RetireAlloyDocumentState(frame);
        }
      });
    }
    if (permissions_ == Permissions::kKeep) return;
    auto* permissions = context->GetPermissionControllerDelegate();
    if (permissions) revoke_ = permissions->PrepareSitePermissions(owns_);
    success_ = !!revoke_;
    if (success_) publication_ = permissions->TakeSitePermissionRetirementPublication();
  }
  void Start(base::WeakPtr<BrowserContext> context) {
    alive_ = this;
    if (!LivingAlloyContext(context)) { ContextEnded(); return; }
    context_ = context;
    ContextWatch::Add(*context, this,
                      base::BindOnce(&Retirement::ContextEnded, weak_factory_.GetWeakPtr()));
    context->ForEachLoadedStoragePartition([&](StoragePartition* partition) {
      partitions_.push_back(std::make_unique<PartitionWatch>(partition, this));
      ++pending_;
      auto weak = static_cast<StoragePartitionImpl*>(partition)->GetWeakPtr();
      partition->GetServiceWorkerContext()->GetAllStorageKeysInfo(base::BindOnce(
          [](scoped_refptr<Retirement> self, base::WeakPtr<StoragePartitionImpl> partition,
             const std::vector<StorageUsageInfo>& keys) {
            if (partition) for (const auto& entry : keys) {
              if (!self->Owns(entry.storage_key.origin())) continue;
              ++self->pending_;
              partition->GetServiceWorkerContext()->DeleteForStorageKey(entry.storage_key,
                  base::BindOnce([](scoped_refptr<Retirement> self, bool ok) {
                    self->success_ = self->success_ && ok; self->Completed();
                  }, self));
            }
            self->Completed();
          }, base::WrapRefCounted(this), weak));
    });
    // Native permission owners are reached through the existing profile
    // delegate. Its map enumerates registered grant owners, closes their old
    // admission and stages revocation before delivering any notification.
    auto* permissions = context->GetPermissionControllerDelegate();
    if (revoke_) std::move(revoke_).Run();
    if (permissions_ == Permissions::kRevoke && permissions && success_) {
      ++pending_;
      permissions->DrainSitePermissions(base::BindOnce(
          [](scoped_refptr<Retirement> self, bool ok) {
            self->success_ = self->success_ && ok; self->Completed();
          }, base::WrapRefCounted(this)));
    }
    for (const auto& partition : partitions_) partition->StopShared();
    // Outermost matching documents own their matching descendants. Resolve IDs
    // afresh because teardown may synchronously remove another selected frame.
    std::set<WebContents*> closing;
    for (const auto id : targets_) {
      auto* frame = RenderFrameHostImpl::FromID(id);
      if (!frame) continue;
      if (frame->IsInBackForwardCache()) {
        frame->EvictFromBackForwardCacheWithReason(BackForwardCacheMetrics::NotRestoredReason::kCacheFlushed);
      } else if (frame->CancelPrerendering(PrerenderCancellationReason(PrerenderFinalStatus::kBrowsingDataRemoved))) {
        continue;
      } else if (!frame->GetParentOrOuterDocument()) {
        auto* contents = WebContents::FromRenderFrameHost(frame);
        if (closing.insert(contents).second) close_.Run(contents);
      } else {
        auto* node = frame->frame_tree_node();
        node->frame_tree().RemoveFrame(node);
      }
    }
    starting_ = false;
    MaybeFinish();
  }
  void FrameGone(GlobalRenderFrameHostId id) { frames_.erase(id); MaybeFinish(); }
  void PageGone(WebContents* page) {
    for (auto it = frames_.begin(); it != frames_.end();) {
      auto* frame = RenderFrameHost::FromID(*it);
      if (!frame || WebContents::FromRenderFrameHost(frame) == page) it = frames_.erase(it);
      else ++it;
    }
    MaybeFinish();
  }
  void Pending() { ++pending_; }
  void Completed() {
    if (ended_) return;
    CHECK_GT(pending_, 0u); --pending_; MaybeFinish();
  }
  void ContextEnded() {
    success_ = success_ && Drained();
    ended_ = true; starting_ = false;
    MaybeFinish();
  }
  bool Drained() const {
    if (ended_) return true;
    if (starting_ || pending_ || !frames_.empty()) return false;
    for (const auto& partition : partitions_) if (!partition->dedicated.empty()) return false;
    return true;
  }
  void MaybeFinish() {
    if (!Drained()) return;
    if (finishing_) return;
    finishing_ = true;
    // Let native service/frame destructors finish before deletion can unlink
    // or acknowledge. This is an event barrier, never a timer/quiet heuristic.
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
        base::BindOnce([](scoped_refptr<Retirement> self) {
          // An already-started worker may announce itself in the unwind turn.
          // Completion is owned by the current barrier state, not a stale
          // observation that happened to be empty when this task was posted.
          if (!self->Drained()) {
            self->finishing_ = false;
            self->MaybeFinish();
            return;
          }
          self->weak_factory_.InvalidateWeakPtrs();
          if (self->context_) self->context_->RemoveUserData(self.get());
          self->pages_.clear(); self->partitions_.clear();
          auto done = std::move(self->done_); self->alive_ = nullptr;
          std::move(done).Run(self->success_, std::move(self->publication_));
        }, base::WrapRefCounted(this)));
  }
 private:
  friend class base::RefCounted<Retirement>;
  ~Retirement() = default;
  const base::RepeatingCallback<bool(const url::Origin&)> owns_;
  const base::RepeatingCallback<void(WebContents*)> close_;
  base::OnceCallback<void(bool, base::OnceClosure)> done_;
  const Permissions permissions_;
  base::OnceClosure publication_;
  base::OnceClosure revoke_;
  scoped_refptr<Retirement> alive_;
  std::vector<std::unique_ptr<PageWatch>> pages_;
  std::vector<std::unique_ptr<PartitionWatch>> partitions_;
  std::set<GlobalRenderFrameHostId> frames_;
  std::vector<GlobalRenderFrameHostId> targets_;
  size_t pending_ = 0;
  bool starting_ = true, finishing_ = false, ended_ = false;
  bool success_ = true;
  base::WeakPtr<BrowserContext> context_;
  base::WeakPtrFactory<Retirement> weak_factory_{this};
};
PageWatch::PageWatch(WebContents* contents, Retirement* owner) : WebContentsObserver(contents), owner_(owner) {}
void PageWatch::RenderFrameDeleted(RenderFrameHost* frame) { owner_->FrameGone(frame->GetGlobalId()); }
void PageWatch::WebContentsDestroyed() { owner_->PageGone(web_contents()); }
PartitionWatch::PartitionWatch(StoragePartition* partition, Retirement* owner)
    : partition_(static_cast<StoragePartitionImpl*>(partition)->GetWeakPtr()), owner_(owner) {
  partition->GetDedicatedWorkerService()->AddObserver(this);
  partition->GetSharedWorkerService()->AddObserver(this);
  partition->GetDedicatedWorkerService()->EnumerateDedicatedWorkers(this);
  partition->GetSharedWorkerService()->EnumerateSharedWorkers(this);
}
PartitionWatch::~PartitionWatch() {
  if (!partition_) return;
  partition_->GetDedicatedWorkerService()->RemoveObserver(this);
  partition_->GetSharedWorkerService()->RemoveObserver(this);
}
void PartitionWatch::OnWorkerCreated(const blink::DedicatedWorkerToken& token, ChildProcessId,
    const url::Origin& origin, DedicatedWorkerCreator) {
  bool owned = owner_->Owns(origin);
  if (!owned && partition_) {
    auto* service = static_cast<DedicatedWorkerServiceImpl*>(partition_->GetDedicatedWorkerService());
    auto* host = service->GetDedicatedWorkerHostFromToken(token);
    auto* frame = host ? host->GetAncestorRenderFrameHost() : nullptr;
    owned = frame && owner_->Owns(frame->GetLastCommittedOrigin());
  }
  if (owned) dedicated.insert(token);
}
void PartitionWatch::OnBeforeWorkerDestroyed(const blink::DedicatedWorkerToken& token, DedicatedWorkerCreator) {
  dedicated.erase(token); owner_->MaybeFinish();
}
void PartitionWatch::OnWorkerCreated(const blink::SharedWorkerToken& token, ChildProcessId,
    const url::Origin& origin, const base::UnguessableToken&) {
  if (!owner_->Owns(origin)) return;
  if (stopping_) TerminateShared(token, true);
  else shared_.push_back(token);
}
void PartitionWatch::TerminateShared(const blink::SharedWorkerToken& token, bool defer) {
  owner_->Pending();
  if (!defer && partition_) {
    partition_->GetSharedWorkerService()->TerminateWorkerAndWait(token,
        base::BindOnce(&Retirement::Completed, base::WrapRefCounted(owner_.get())));
    return;
  }
  // OnWorkerCreated can run in the host constructor. Unwind it before asking
  // the service to destroy that host; the native completion remains counted.
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, base::BindOnce(
      [](base::WeakPtr<StoragePartitionImpl> partition, blink::SharedWorkerToken token,
         scoped_refptr<Retirement> owner) {
        if (!partition) { owner->Completed(); return; }
        partition->GetSharedWorkerService()->TerminateWorkerAndWait(token,
            base::BindOnce(&Retirement::Completed, owner));
      }, partition_, token, base::WrapRefCounted(owner_.get())));
}
void PartitionWatch::StopShared() {
  stopping_ = true;
  if (!partition_) return;
  for (const auto& token : shared_) TerminateShared(token, false);
  shared_.clear();
}
}  // namespace
BrowserContext* LivingAlloyContext(const base::WeakPtr<BrowserContext>& context) {
  // The parts of a context go before it does. Whoever they still answer while they go
  // finds a context that can no longer be asked anything.
  return context && BrowserContextImpl::From(context.get()) && !context->ShutdownStarted()
             ? context.get()
             : nullptr;
}

void RetireAlloyFirstPartyStores(BrowserContext* context,
                                 const net::AlloyNetworkRecordTarget& target,
                                 base::OnceCallback<void(bool)> done) {
  CHECK(context); CHECK(done);
  // Self-owned until every asked store has answered or the context has ended.
  auto* retirement = new FirstPartyStoresRetirement(context, target, std::move(done));
  retirement->Start(context);
}

base::OnceClosure PrepareAlloySiteRetirement(BrowserContext* context,
    base::RepeatingCallback<bool(const url::Origin&)> owns,
    base::RepeatingCallback<void(WebContents*)> close_page,
    base::OnceCallback<void(bool, base::OnceClosure)> done) {
  CHECK(context); CHECK(owns); CHECK(close_page); CHECK(done);
  auto retirement = base::MakeRefCounted<Retirement>(std::move(owns), std::move(close_page), std::move(done),
                                                     Retirement::Permissions::kRevoke);
  retirement->Prepare(context);
  return base::BindOnce(&Retirement::Start, std::move(retirement), context->GetWeakPtr());
}
void RetireAlloySiteState(BrowserContext* context,
    base::RepeatingCallback<bool(const url::Origin&)> owns,
    base::RepeatingCallback<void(WebContents*)> close_page,
    base::OnceCallback<void(bool, base::OnceClosure)> done) {
  CHECK(context); CHECK(owns); CHECK(close_page); CHECK(done);
  PrepareAlloySiteRetirement(context, std::move(owns), std::move(close_page), std::move(done)).Run();
}
void EndAlloySiteDocuments(BrowserContext* context,
    base::RepeatingCallback<bool(const url::Origin&)> owns,
    base::RepeatingCallback<void(WebContents*)> close_page, base::OnceClosure done) {
  CHECK(context); CHECK(owns); CHECK(close_page); CHECK(done);
  auto ending = base::MakeRefCounted<Retirement>(std::move(owns), std::move(close_page),
      base::BindOnce([](base::OnceClosure done, bool, base::OnceClosure) {
        std::move(done).Run();
      }, std::move(done)), Retirement::Permissions::kKeep);
  ending->Prepare(context);
  ending->Start(context->GetWeakPtr());
}
}  // namespace content
