// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_INTEGRATION_NATIVE_REQUESTS_H_
#define BRAVE_ALLOY_GUEST_INTEGRATION_NATIVE_REQUESTS_H_

#include "base/memory/weak_ptr.h"
#include "base/task/single_thread_task_runner.h"
#include "brave/alloy/guest/integration/request_owner.h"
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/stream/interaction.h"
#include "content/public/browser/alloy_guest_integration.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/frame_tree_node_id.h"

namespace alloy::guest::integration {

class NativeRequests : public content::WebContentsObserver {
 public:
  using Event = std::function<void(Owner, std::string, std::string)>;
  using Owns = std::function<bool(Owner)>;
  using UiDispatch = std::function<void(Owner, const stream::InteractionData&,
                                         std::function<void(std::string)>, DeliveryCheck)>;
  NativeRequests(Owner owner, Event event, Owns owns,
                   std::function<uint64_t()> clock,
                    std::function<uint64_t()> generation, UiDispatch ui,
                    std::shared_ptr<ViewReferee> referee,
                    scoped_refptr<base::SingleThreadTaskRunner> deadline_runner = {});
  ~NativeRequests() override;
  void Bind(content::WebContents* contents);
  void SetOwner(Owner owner);
  void Call(Owner owner, const std::string& operation,
            const std::string& payload, ProviderReply reply, DeliveryCheck check = {});
  // Ends what lost its document or its owner. True when there was any.
  bool Sweep();
  void Notify(std::string operation, base::DictValue details);
  void Close();

 private:
  void DidStartNavigation(content::NavigationHandle* navigation) override;
  void DidFinishNavigation(content::NavigationHandle* navigation) override;
  void WebContentsDestroyed() override;
  void Request(content::RenderFrameHost* original,
                content::AlloyGuestIntegration::Operation operation,
                content::AlloyGuestIntegrationData data,
                content::AlloyGuestIntegration::Reply reply);
  base::RepeatingCallback<bool()> Capture(content::RenderFrameHost* original,
      bool document_only, base::OnceClosure retired = {}, int64_t download_navigation = 0);
  std::vector<base::OnceClosure> TakeRetiredCaptures();
  struct PendingAction;
  std::shared_ptr<PendingAction> AdmitAction(Owner owner, stream::InteractionData action,
                                            ProviderReply reply);
  static void FinishAction(std::shared_ptr<PendingAction> action, std::string outcome,
                           ProviderResult result = ProviderResult::kOk,
                           std::optional<uint64_t> dispatch_us = std::nullopt);
  void DispatchUiAction(Owner owner, const stream::InteractionData& action,
                        std::shared_ptr<PendingAction> pending, DeliveryCheck guard);
  void CompleteUiAction(Owner owner, const stream::InteractionData& action,
                        std::shared_ptr<PendingAction> pending, DeliveryCheck guard);
  Owner owner_;
  const Event event_;
  const Owns owns_;
  const std::function<uint64_t()> clock_;
  const std::function<uint64_t()> generation_;
  const UiDispatch ui_;
  const std::shared_ptr<ViewReferee> referee_;
  const scoped_refptr<base::SingleThreadTaskRunner> deadline_runner_;
  bool attached_ = false;
  bool closed_ = false;
  RequestOwner requests_;
  struct PendingInfo;
  struct DocumentCapture;
  std::vector<std::weak_ptr<DocumentCapture>> document_captures_;
  std::map<int64_t, content::FrameTreeNodeId> navigating_frames_;
  std::map<uint64_t, std::shared_ptr<PendingInfo>> pending_;
  uint64_t last_action_ = 0;
  base::WeakPtr<content::WebContents> contents_;
  base::WeakPtrFactory<NativeRequests> weak_{this};
};

}  // namespace alloy::guest::integration
#endif
