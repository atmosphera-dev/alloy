// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/public/browser/alloy_document_identity.h"

#include <map>
#include <memory>

#include "base/process/alloy_guest_runtime.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "content/browser/renderer_host/frame_tree_node.h"
#include "content/browser/renderer_host/navigation_request.h"
#include "content/browser/renderer_host/render_frame_host_impl.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/alloy_document_state.h"
#include "content/public/browser/document_user_data.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "net/base/net_errors.h"
#include "net/base/schemeful_site.h"

namespace content {
namespace {
const char kNavigationNoiseKey = 0;
class NavigationNoise final : public base::SupportsUserData::Data {
 public:
  const base::Token token = base::Token::CreateRandom();
  // By site as Shields stores them, so that no site of a redirect knows another by it.
  std::map<net::SchemefulSite, base::Token> sites;
};

NavigationNoise& GetNavigationNoise(NavigationHandle* navigation) {
  auto* data = static_cast<NavigationNoise*>(
      navigation->GetUserData(&kNavigationNoiseKey));
  if (!data) {
    auto owned = std::make_unique<NavigationNoise>();
    data = owned.get();
    navigation->SetUserData(&kNavigationNoiseKey, std::move(owned));
  }
  return *data;
}

bool IsStateless(BrowserContext& context) {
  return alloy::site_records::RequestContextPolicy::IsStateless(context);
}

class DocumentNoise final : public DocumentUserData<DocumentNoise> {
 public:
  ~DocumentNoise() override = default;
  base::Token token = base::Token::CreateRandom();
 private:
  explicit DocumentNoise(RenderFrameHost* frame) : DocumentUserData(frame) {}
  friend class DocumentUserData<DocumentNoise>;
  DOCUMENT_USER_DATA_KEY_DECL();
};
DOCUMENT_USER_DATA_KEY_IMPL(DocumentNoise);
}  // namespace

bool AlloyNoiseWaitsForPage(BrowserContext& context) {
  return !IsStateless(context) && !alloy_guest_is_runtime();
}

bool AlloyNoisePassesWithPage(NavigationHandle* navigation) {
  if (auto* parent = navigation->GetParentFrameOrOuterDocument()) {
    return AlloyNoisePassesWithPage(parent);
  }
  auto& context = *navigation->GetWebContents()->GetBrowserContext();
  // IsErrorPage() is false until the commit.
  return IsStateless(context) ||
         (AlloyNoiseWaitsForPage(context) && navigation->GetNetErrorCode() != net::OK);
}

bool AlloyNoisePassesWithPage(RenderFrameHost* frame) {
  auto& context = *frame->GetBrowserContext();
  return IsStateless(context) || (AlloyNoiseWaitsForPage(context) &&
                                  frame->GetOutermostMainFrame()->IsErrorDocument());
}

base::Token AlloyPendingNoiseIdentity(NavigationHandle* navigation, const GURL& url) {
  auto& token = GetNavigationNoise(navigation).sites[net::SchemefulSite(url)];
  if (token.is_zero()) token = base::Token::CreateRandom();
  return token;
}

std::optional<base::Token> AlloyRequestNoiseIdentity(
    BrowserContext& context, RenderFrameHost* frame, const GURL& top_url, bool top_page) {
  if (!AlloyNoiseWaitsForPage(context)) return std::nullopt;
  if (top_page) {
    auto* navigation = frame ? static_cast<RenderFrameHostImpl*>(frame)
                                   ->frame_tree_node()->navigation_request()
                             : nullptr;
    return navigation ? AlloyPendingNoiseIdentity(navigation, top_url)
                      : base::Token::CreateRandom();
  }
  if (!frame) return std::nullopt;
  if (AlloyNoisePassesWithPage(frame)) return AlloyDocumentNoiseIdentity(frame);
  // Something fetched ahead for a page of another site.
  if (net::SchemefulSite(frame->GetOutermostMainFrame()->GetLastCommittedURL()) !=
      net::SchemefulSite(top_url)) {
    return base::Token::CreateRandom();
  }
  return std::nullopt;
}

base::Token AlloyDocumentNoiseIdentity(RenderFrameHost* frame) {
  if (!AlloyDocumentStateAdmitted(frame) ||
      !AlloyDocumentStateAdmitted(frame->GetOutermostMainFrame())) return {};
  return DocumentNoise::GetOrCreateForCurrentDocument(
             frame->GetOutermostMainFrame())->token;
}

base::Token AlloyDocumentNoiseIdentityForNavigation(
    NavigationHandle* navigation) {
  if (auto* parent = navigation->GetParentFrameOrOuterDocument()) {
    return AlloyDocumentNoiseIdentity(parent);
  }
  return GetNavigationNoise(navigation).token;
}

void AlloyCommitDocumentNoiseIdentity(RenderFrameHost* frame,
                                      NavigationHandle* navigation) {
  if (!AlloyDocumentStateAdmitted(frame)) return;
  if (!frame->GetParentOrOuterDocument() &&
      AlloyNoisePassesWithPage(navigation)) {
    DocumentNoise::GetOrCreateForCurrentDocument(frame)->token =
        AlloyDocumentNoiseIdentityForNavigation(navigation);
  }
}
}  // namespace content
