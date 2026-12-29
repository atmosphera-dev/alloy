// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/public/browser/alloy_document_state.h"

#include "content/browser/alloy_embedded_state.h"
#include "content/browser/alloy_network_generation.h"
#include "content/browser/navigation_or_document_handle.h"
#include "content/browser/renderer_host/frame_tree_node.h"
#include "content/browser/renderer_host/navigation_request.h"
#include "content/browser/renderer_host/render_frame_host_impl.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/navigation_handle.h"
#include "brave/alloy/site_records/native_profile_configuration.h"
#include "components/keyed_service/core/service_creation_gate.h"
#include "content/public/browser/storage_partition.h"
#include "net/base/net_errors.h"
#include "content/public/browser/web_contents.h"

namespace content {
void RecordAlloyCommittedSiteVisit(NavigationHandle* navigation) {
  if (!navigation || !navigation->HasCommitted() || navigation->IsSameDocument()) return;
  auto* frame = navigation->GetRenderFrameHost();
  const auto* input = alloy::site_records::NativeProfileConfiguration::Get(*frame->GetBrowserContext());
  // This commit was sent before a lock began. The page ends in a moment, and until then
  // it leaves no visit and opens no store.
  if (input && !input->navigation_open()) {
    RetireAlloyDocumentState(frame);
    return;
  }
  // It was sent before the site was refused.
  if (input && !navigation->IsErrorPage() && input->RefusesSite(frame->GetLastCommittedOrigin())) {
    RetireAlloyDocumentState(frame);
    input->RefusedDocumentArrived(frame->GetLastCommittedOrigin());
    return;
  }
  if (!navigation->IsInPrimaryMainFrame() || navigation->IsErrorPage() ||
      !AlloyDocumentStateAdmitted(frame)) return;
  if (input) input->DidCommitSiteVisit(navigation->GetURL(), frame->GetLastCommittedOrigin());
}
bool AlloyRefusesDocument(NavigationHandle& navigation) {
  const auto* input = alloy::site_records::NativeProfileConfiguration::Get(
      *navigation.GetWebContents()->GetBrowserContext());
  if (!input) return false;
  const auto origin = navigation.GetOriginToCommit();
  return origin && input->RefusesSite(*origin);
}
bool AlloyRefusalNeedsItsName(NavigationHandle& navigation) {
  const auto* input = alloy::site_records::NativeProfileConfiguration::Get(
      *navigation.GetWebContents()->GetBrowserContext());
  return input && navigation.GetNetErrorCode() == net::ERR_FAILED &&
         input->RefusesSite(url::Origin::Create(navigation.GetURL()));
}
bool AlloyDocumentStateAdmitted(RenderFrameHost* frame) {
  return frame && !frame->GetBrowserContext()->ShutdownStarted() &&
         ServiceCreationGate::AllowsNewGrants(*frame->GetBrowserContext()) &&
         static_cast<RenderFrameHostImpl*>(frame)->IsAlloyStateAdmissionOpen();
}

void RetireAlloyDocumentState(RenderFrameHost* frame) {
  if (frame) static_cast<RenderFrameHostImpl*>(frame)->document_associated_data().RetireAlloyState();
}

base::WeakPtr<base::SupportsUserData> AlloyDocumentStateOwner(
    RenderFrameHost* frame) {
  return AlloyDocumentStateAdmitted(frame)
             ? static_cast<RenderFrameHostImpl*>(frame)
                   ->GetNavigationOrDocumentHandle()
                   ->GetAlloyStateOwner()
             : base::WeakPtr<base::SupportsUserData>();
}

base::WeakPtr<base::SupportsUserData> AlloyNavigationStateOwner(
    NavigationHandle* navigation) {
  return navigation
             ? static_cast<NavigationRequest*>(navigation)->GetAlloyStateOwner()
             : base::WeakPtr<base::SupportsUserData>();
}

base::WeakPtr<base::SupportsUserData> AlloyPendingNavigationStateOwner(
    FrameTreeNodeId id) {
  auto* node = FrameTreeNode::GloballyFindByID(id);
  return node ? AlloyNavigationStateOwner(node->navigation_request())
              : base::WeakPtr<base::SupportsUserData>();
}

base::SupportsUserData* AlloyStateOwnerForContext(
    const base::WeakPtr<base::SupportsUserData>& owner,
    BrowserContext* context) {
  if (!owner || !context || !ServiceCreationGate::AllowsNewGrants(*context))
    return nullptr;
  auto* handle = static_cast<NavigationOrDocumentHandle*>(owner.get());
  return handle->GetAlloyStateBrowserContext() == context ? owner.get()
                                                          : nullptr;
}

AlloyEmbeddedResolution AlloyEmbeddedStateForStateOwner(
    const base::WeakPtr<base::SupportsUserData>& owner,
    BrowserContext* context) {
  AlloyEmbeddedResolution closed;
  closed.temporary_admission_closed = true;
  auto* original = AlloyStateOwnerForContext(owner, context);
  if (!original)
    return closed;
  auto* handle = static_cast<NavigationOrDocumentHandle*>(original);
  if (auto* frame = handle->GetDocument()) {
    if (!frame->IsActive() || !AlloyDocumentStateAdmitted(frame))
      return closed;
    return GetAlloyEmbeddedStateForDocument(frame);
  }
  if (auto* navigation = handle->GetNavigationRequest()) {
    return GetAlloyEmbeddedStateForNavigation(
        navigation, url::Origin::Create(navigation->GetURL()));
  }
  return closed;
}

network::mojom::NetworkContext* AlloyNetworkContextForStateOwner(
    const base::WeakPtr<base::SupportsUserData>& owner,
    BrowserContext* context) {
  if (!AlloyStateOwnerForContext(owner, context))
    return GetAlloyNetworkContextForDocument(nullptr);
  if (AlloyEmbeddedStateForStateOwner(owner, context).temporary_admission_closed)
    return GetAlloyNetworkContextForDocument(nullptr);
  auto* handle = static_cast<NavigationOrDocumentHandle*>(owner.get());
  if (auto* frame = handle->GetDocument()) {
    return GetAlloyNetworkContextForDocument(
        static_cast<RenderFrameHostImpl*>(frame));
  }
  if (auto* navigation = handle->GetNavigationRequest()) {
    auto generation = navigation->GetAlloyNetworkGeneration();
    return generation ? generation->GetNetworkContext()
                      : navigation->frame_tree_node()
                            ->current_frame_host()
                            ->GetStoragePartition()
                            ->GetNetworkContext();
  }
  return GetAlloyNetworkContextForDocument(nullptr);
}
}  // namespace content
