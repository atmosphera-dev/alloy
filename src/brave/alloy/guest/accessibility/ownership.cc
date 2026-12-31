// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/ownership.h"
#include <algorithm>
#include <limits>
#include <utility>
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_number_conversions.h"
#include "brave/alloy/guest/accessibility/ax_actions.h"
#include "brave/alloy/guest/accessibility/projection.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "content/browser/renderer_host/render_frame_host_impl.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/web_contents.h"
#include "ui/accessibility/ax_node.h"

namespace alloy::guest::accessibility {
namespace {
// As long as a page that is loading waits between two updates of its own.
constexpr base::TimeDelta kBetweenQuestions = base::Milliseconds(350);
}
Connector::Connector(Owner owner, CefRefPtr<CefBrowser> browser,
                       std::function<Geometry()> geometry,
                       std::function<uint64_t()> clock, Event event,
                       std::shared_ptr<ViewReferee> referee, InOrder in_order)
    : content::WebContentsObserver(CefBrowserHostBase::FromBrowser(browser)->GetWebContents()),
      owner_(owner), browser_(browser), geometry_(std::move(geometry)),
      clock_(std::move(clock)), event_(std::move(event)),
      referee_(std::move(referee)), in_order_(std::move(in_order)),
      alive_([this](const ui::AXTreeID& id, int node) {
        const auto* tree = trees_.Find(id);
        return tree && tree->GetFromId(node);
      }) {}
Connector::~Connector() = default;
void Connector::SetOwner(Owner owner) {
  if (retired_ || owner == owner_) return;
  owner_ = owner;
  unanswered_.Reset();
  trees_.Clear(); pending_frames_.clear(); events_.Clear();
  if (started_) DescribePageAgain();
}
void Connector::GeometryChanged() {
  if (!started_ || retired_) return;
  DescribePageAgain();
}
void Connector::Retire() {
  retired_ = true; ask_again_.Stop(); trees_.Clear(); Observe(nullptr); browser_ = nullptr;
}
content::RenderFrameHost* Connector::Frame(const ui::AXTreeID& id) const {
  auto* frame = content::RenderFrameHost::FromAXTreeID(id);
  if (!(!retired_ && web_contents() && geometry_().ready && frame && frame->IsActive() &&
      frame->IsRenderFrameLive() && frame->GetAXTreeID() == id &&
      frame->GetMainFrame() == web_contents()->GetPrimaryMainFrame() &&
      content::WebContents::FromRenderFrameHost(frame) == web_contents())) return nullptr;
  for (auto* ancestor = frame; ancestor; ancestor = ancestor->GetParent())
    if (pending_frames_.contains(ancestor->GetFrameTreeNodeId())) return nullptr;
  return frame;
}
content::RenderFrameHost* Connector::PageFrame(content::FrameTreeNodeId node) const {
  content::RenderFrameHost* found = nullptr;
  if (web_contents()) web_contents()->GetPrimaryMainFrame()->ForEachRenderFrameHost(
      [&](content::RenderFrameHost* frame) { if (frame->GetFrameTreeNodeId() == node) found = frame; });
  return found;
}
void Connector::Start() {
  // Pinned CEF selects kAXModeWebContentsOnly for OSR. It deliberately does
  // not create BrowserAccessibilityManager/platform accessible objects.
  browser_->GetHost()->SetAccessibilityState(STATE_ENABLED);
  // It can have been on already, and a page that is still loading describes
  // itself only when it is asked.
  if (web_contents()) DescribeAgain(web_contents()->GetPrimaryMainFrame());
}
void Connector::DescribeAgain(content::RenderFrameHost* frame) {
  if (retired_ || !web_contents()) return;
  frame->ForEachRenderFrameHost([this](content::RenderFrameHost* described) {
    if (content::WebContents::FromRenderFrameHost(described) != web_contents()) return;
    trees_.Remove(described->GetAXTreeID());
    asked_.Restart(described->GetAXTreeID());
    // The same mode with a new token: the page sends its whole tree, also while
    // it is loading, and Chromium ignores what it sent before.
    static_cast<content::RenderFrameHostImpl*>(described)->UpdateAccessibilityMode();
  });
}
void Connector::DescribePageAgain() {
  trees_.Clear(); Publish(true);
  if (!retired_ && web_contents()) DescribeAgain(web_contents()->GetPrimaryMainFrame());
}
void Connector::AskFrame(content::RenderFrameHost* frame) {
  // The same question as above. A frame without a process would never answer it.
  if (frame->IsRenderFrameLive() && asked_.Ask(frame->GetAXTreeID()))
    static_cast<content::RenderFrameHostImpl*>(frame)->UpdateAccessibilityMode();
}
void Connector::AskPage() {
  if (retired_ || !web_contents() || !page_asked_.Ask()) return;
  ask_again_.Start(FROM_HERE, kBetweenQuestions, base::BindOnce([](Connector* self) {
    if (self->page_asked_.Close()) self->AskPage();
  }, base::Unretained(this)));
  web_contents()->GetPrimaryMainFrame()->ForEachRenderFrameHost([this](content::RenderFrameHost* frame) {
    if (content::WebContents::FromRenderFrameHost(frame) == web_contents()) AskFrame(frame);
  });
}
void Connector::Call(Owner owner, const std::string& operation,
                       const std::string& payload, ProviderReply reply) {
  if (retired_ || owner != owner_ || !browser_) { reply(ProviderResult::kCancelled, {}); return; }
  if (operation == "start") {
    if (started_ || !payload.empty()) { reply(ProviderResult::kFailed, {}); return; }
    started_ = true; Publish(true); Start();
  } else if (operation == "resync") {
    if (!started_ || !payload.empty()) { reply(ProviderResult::kFailed, {}); return; }
    if (gate_.paused()) {
      // The snapshot of the resume is the answer. Whoever called waits for none now.
      ask_at_resume_ = true;
      reply(ProviderResult::kOk, kPausedReply); return;
    }
    // At once what is known here: the page can hang, or its process can be gone.
    Publish(true); AskPage();
  } else if (operation == "taken") {
    uint64_t sequence = 0;
    if (!started_ || !base::StringToUint64(payload, &sequence)) { reply(ProviderResult::kFailed, {}); return; }
    if (gate_.Taken(sequence)) Publish(false);
  } else if (operation == "pause") {
    if (!started_ || !payload.empty()) { reply(ProviderResult::kFailed, {}); return; }
    // The trees still follow the page: nothing in them gets another identity, and actions
    // are checked against them.
    gate_.Pause(); events_.Clear();
  } else if (operation == "resume") {
    if (!started_ || !payload.empty()) { reply(ProviderResult::kFailed, {}); return; }
    gate_.Resume(); Publish(true);
    if (std::exchange(ask_at_resume_, false)) AskPage();
  } else if (operation == "action") {
    if (!started_) { reply(ProviderResult::kFailed, {}); return; }
    Action(payload, std::move(reply));
    return;
  } else { reply(ProviderResult::kUnavailable, {}); return; }
  reply(ProviderResult::kOk, {});
}
void Connector::Publish(bool snapshot, const ui::AXTreeID& id,
                         const ui::AXUpdatesAndEvents* events) {
  if (retired_ || sequence_ == std::numeric_limits<uint64_t>::max()) return;
  // The live native frame registry, not a late deletion callback's current ID,
  // owns retirement. This also covers inactive/BFCache frames and descendants
  // hidden by a pending ancestor navigation.
  const auto owns = [this](const ui::AXTreeID& tree) { return Frame(tree) != nullptr; };
  trees_.Prune(owns); asked_.Prune(owns);
  if (events && !gate_.paused()) for (const auto& event : events->events) events_.Add(id, event, alive_);
  if (snapshot ? gate_.StartOver() : gate_.Changed()) Send(snapshot);
}
void Connector::Send(bool snapshot) {
  auto geometry = geometry_();
  auto* main_frame = web_contents() ? web_contents()->GetPrimaryMainFrame() : nullptr;
  const auto root_tree = main_frame ? main_frame->GetAXTreeID() : ui::AXTreeIDUnknown();
  const auto* native_tree = trees_.Find(root_tree);
  const auto* native_root = native_tree ? native_tree->root() : nullptr;
  // Blink's bounds are layout/device pixels on this Linux pin. Match the root
  // viewport before applying M3's inverse scale; do not relabel old-scale AX
  // data while new visual properties are still in flight. The raw root bounds
  // exclude the separate pinch/visual-viewport transform, which remains applied
  // by AXTree's coordinate composition.
  const bool bounds_ready = native_root && geometry.scale > 0 &&
      native_root->data().relative_bounds.bounds.width() == geometry.pixel_width &&
      native_root->data().relative_bounds.bounds.height() == geometry.pixel_height;
  auto body = snapshot ? trees_.Snapshot(geometry.scale, bounds_ready)
                       : trees_.Delta(geometry.scale, bounds_ready);
  body.Set("document", base::NumberToString(owner_.document));
  body.Set("geometry", base::NumberToString(geometry.generation));
  body.Set("scale", geometry.scale);
  body.Set("root_tree", root_tree == ui::AXTreeIDUnknown() ? std::string() : root_tree.ToString());
  auto* native_view = web_contents() ? web_contents()->GetRenderWidgetHostView() : nullptr;
  body.Set("view_focused", native_view && native_view->AccessibilityHasFocus());
  body.Set("sequence", base::NumberToString(++sequence_));
  body.Set("snapshot", snapshot);
  body.Set("capture_us", base::NumberToString(clock_()));
  body.Set("events", events_.Take(alive_));
  gate_.Sent(0);  // Nobody can take it before it is complete.
  auto json = base::WriteJson(body);
  if (!json) { event_(owner_, "unavailable", "invalid accessibility values"); return; }
  // Frame trees are not limited to the envelope's URL-sized field. Transfer one
  // atomic semantic update in checked parts on the existing ordered route.
  for (size_t offset = 0; offset < json->size();) {
    const size_t count = std::min<size_t>(ALLOY_GUEST_CONTROL_CHUNK_SIZE, json->size() - offset);
    std::string part;
    if (!PackFields({base::NumberToString(sequence_), base::NumberToString(json->size()),
                      base::NumberToString(offset), json->substr(offset, count)}, &part)) {
      event_(owner_, "unavailable", "invalid accessibility part"); return;
    }
    event_(owner_, "update-part", std::move(part));
    offset += count;
  }
  gate_.Sent(sequence_);
}
void Connector::AccessibilityEventReceived(const ui::AXUpdatesAndEvents& details) {
  auto* frame = started_ ? Frame(details.ax_tree_id) : nullptr;
  if (!frame || trees_.IsEarly(details)) return;
  if (!trees_.Update(details)) { DescribeAgain(frame); Publish(false); return; }
  Publish(false, details.ax_tree_id, &details);
  // Chromium refuses what a frame sent before it was asked, and the browser's own
  // reports have no elements. So the first update with some is the answer.
  if (TreeStream::HasNodes(details) && asked_.Answered(details.ax_tree_id)) AskFrame(frame);
}
void Connector::AccessibilityLocationChangesReceived(const ui::AXTreeID& id,
    ui::AXLocationAndScrollUpdates& details) {
  auto* frame = started_ ? Frame(id) : nullptr;
  if (!frame) return;
  if (!trees_.Location(id, details)) { DescribeAgain(frame); Publish(false); return; }
  Publish(false);
}
void Connector::Remove(content::RenderFrameHost* frame) {
  if (!frame) return;
  auto id = frame->GetAXTreeID();
  trees_.Remove(id);
  if (started_ && !retired_) Publish(false);
}
void Connector::DidStartNavigation(content::NavigationHandle* navigation) {
  if (navigation->IsSameDocument()) return;
  const auto node = navigation->GetFrameTreeNodeId();
  pending_frames_.insert(node);
  if (auto* frame = PageFrame(node)) frame->ForEachRenderFrameHost(
      [this](content::RenderFrameHost* descendant) {
    if (content::WebContents::FromRenderFrameHost(descendant) == web_contents())
      trees_.Remove(descendant->GetAXTreeID());
  });
  if (started_ && !retired_) Publish(false);
}
void Connector::DidFinishNavigation(content::NavigationHandle* navigation) {
  if (navigation->IsSameDocument()) return;
  const auto node = navigation->GetFrameTreeNodeId();
  pending_frames_.erase(node);
  if (!started_ || retired_) return;
  // Whatever these frames sent during the navigation was refused, also when
  // the navigation failed and the old document stays.
  if (auto* frame = PageFrame(node)) DescribeAgain(frame);
  Publish(false);
}
void Connector::RenderFrameDeleted(content::RenderFrameHost* frame) { Remove(frame); }
void Connector::RenderFrameHostChanged(content::RenderFrameHost* old_frame,
                                       content::RenderFrameHost*) { Remove(old_frame); }
void Connector::RenderFrameHostStateChanged(content::RenderFrameHost*,
    content::RenderFrameHost::LifecycleState, content::RenderFrameHost::LifecycleState) {
  if (started_ && !retired_) Publish(false);
}
void Connector::OnWebContentsFocused(content::RenderWidgetHost*) { if (started_ && !retired_) Publish(false); }
void Connector::OnWebContentsLostFocus(content::RenderWidgetHost*) { if (started_ && !retired_) Publish(false); }
void Connector::Action(const std::string& payload, ProviderReply reply) {
  stream::InteractionData input;
  if (!stream::UnpackInteraction(payload, &input) || !stream::FitsInteraction(input)) {
    reply(ProviderResult::kFailed, {}); return;
  }
  const auto receipt = InteractionReceipt(event_, owner_, input, reply);
  const auto ticket = referee_->AdmitNativeInteraction(Feature::kAccessibility,
      {owner_, input.generation, ViewReferee::Kind::kInteraction, input.id}, receipt, reply);
  if (!ticket) { receipt({ViewReferee::Outcome::kRetired}); return; }
  if (input.id <= last_action_) {
    referee_->ResolveWithClaim(ticket, {ViewReferee::Outcome::kDelivered,
        ViewReferee::ActionResult{clock_(), "rejected:event-order"}});
    return;
  }
  last_action_ = input.id;
  const auto details = base::JSONReader::ReadDict(input.details, base::JSON_PARSE_RFC);
  const auto* tree = details ? details->FindString("tree") : nullptr;
  in_order_(tree ? *tree : std::string(), [this, ticket, input] { Perform(ticket, input); });
}
void Connector::Perform(ViewReferee::Ticket ticket, const stream::InteractionData& input) {
  if (!referee_->Pending(ticket)) return;  // Retired while it waited.
  std::string reason;
  auto details = base::JSONReader::ReadDict(input.details, base::JSON_PARSE_RFC);
  auto action = details ? ParseAction(*details) : std::nullopt;
  auto geometry = geometry_();
  uint64_t tree_generation = 0, node_generation = 0;
  const auto* tree_epoch = details ? details->FindString("tree_generation") : nullptr;
  const auto* node_epoch = details ? details->FindString("node_generation") : nullptr;
  if (input.document != owner_.document || input.generation != geometry.generation || !geometry.ready)
    reason = "stale-generation";
  else if (input.kind != "ax" || input.surface || input.dispatch_us || !input.outcome.empty() ||
           !action || !tree_epoch || !node_epoch ||
           !base::StringToUint64(*tree_epoch, &tree_generation) ||
           !base::StringToUint64(*node_epoch, &node_generation)) reason = "invalid";
  else if (!trees_.Resolve(action->target_tree_id.ToString(), tree_generation,
                            action->target_node_id, node_generation)) reason = "stale-node";
  auto* frame = reason.empty() ? Frame(action->target_tree_id) : nullptr;
  if (reason.empty() && !frame) reason = "retired-frame";
  if (!reason.empty()) {
    referee_->ResolveWithClaim(ticket, {ViewReferee::Outcome::kDelivered,
        ViewReferee::ActionResult{clock_(), "rejected:" + reason}});
    return;
  }
  referee_->CommitWithClaim(ticket,
      {ViewReferee::Outcome::kDelivered, ViewReferee::ActionResult{clock_(), "accepted"}}, {},
      [this, frame, action = *action] {
        static_cast<content::RenderFrameHostImpl*>(frame)->AlloyAccessibilityPerformAction(
            action, base::BindOnce([](std::function<void()> performed) { performed(); },
                                   unanswered_.Sent(action.target_tree_id.ToString())));
      });
}
}  // namespace alloy::guest::accessibility
