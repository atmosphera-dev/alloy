// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/devtools_host.h"

#include <utility>

#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/strings/string_view_util.h"
#include "brave/alloy/guest/devtools/cdp_gate.h"
#include "brave/alloy/guest/devtools/wire.h"
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/web_contents.h"

namespace alloy::guest::devtools {

DevToolsHost::DevToolsHost(AgentFactory agent, Event event)
    : agent_factory_(std::move(agent)), event_(std::move(event)) {}

DevToolsHost::~DevToolsHost() {
  closed_ = true;
  attachment_ = 0;
  // The agent holds a plain pointer to its client.
  DetachAgent();
}

// static
DevToolsHost::AgentFactory DevToolsHost::AgentFor(
    content::WebContents* contents) {
  return base::BindRepeating(
      [](const base::WeakPtr<content::WebContents>& contents) {
        return contents
                   ? content::DevToolsAgentHost::GetOrCreateFor(contents.get())
                   : nullptr;
      },
      contents->GetWeakPtr());
}

bool DevToolsHost::Call(const std::string& operation,
                        const std::string& payload) {
  if (closed_) {
    return false;
  }
  if (operation == kAttachOperation) {
    return Attach(payload);
  }
  if (operation == kSendPartOperation) {
    return SendPart(payload);
  }
  if (operation == kDetachOperation) {
    return Detach(payload);
  }
  return false;
}

void DevToolsHost::Close() {
  closed_ = true;
  EndAttachment();
}

bool DevToolsHost::Attach(const std::string& payload) {
  const auto attachment = UnpackAttachment(payload);
  // |agent_| without an attachment is a session still ending under a running
  // command; that command's return releases it.
  if (!attachment || *attachment <= last_attachment_ || attachment_ || agent_) {
    return false;
  }
  auto agent = agent_factory_.Run();
  if (!agent) {
    return false;
  }
  last_attachment_ = *attachment;
  attachment_ = *attachment;
  next_sequence_ = 1;
  incoming_.Reset();
  agent_ = agent;
  if (!agent->AttachClient(this)) {
    attachment_ = 0;
    agent_ = nullptr;
    return false;
  }
  return true;
}

bool DevToolsHost::SendPart(const std::string& payload) {
  auto part = UnpackMessagePart(payload);
  if (!part || !attachment_ || part->attachment != attachment_) {
    return false;
  }
  std::string command;
  switch (incoming_.Push(part->chunk, &command)) {
    case CdpReassembler::Status::kNeedMore:
      return true;
    case CdpReassembler::Status::kInvalid:
      return false;
    case CdpReassembler::Status::kComplete:
      break;
  }
  // The app's own text ends here; Chromium only gets what the gate rebuilt.
  const auto gate = EvaluateCdpCommand(std::exchange(command, {}));
  if (gate.allowed) {
    Dispatch(gate.command_json);
  } else {
    EmitMessage(gate.refusal_error_json);
  }
  return true;
}

bool DevToolsHost::Detach(const std::string& payload) {
  const auto attachment = UnpackAttachment(payload);
  if (!attachment || *attachment != attachment_) {
    return false;
  }
  EndAttachment();
  return true;
}

void DevToolsHost::Dispatch(const std::string& command) {
  auto agent = agent_;
  auto weak = weak_factory_.GetWeakPtr();
  // A command can answer, close this view or lose its target before it
  // returns. The native session must outlive its own running command.
  dispatching_ = true;
  agent->DispatchProtocolMessage(this, base::as_byte_span(command));
  if (!weak) {
    return;
  }
  dispatching_ = false;
  if (!attachment_) {
    DetachAgent();
  }
}

void DevToolsHost::EmitMessage(std::string_view message) {
  auto parts = PackMessage(attachment_, next_sequence_, message);
  if (!parts) {
    // Too large to carry. The app must not keep waiting on a channel that
    // silently lost a message.
    const auto attachment = attachment_;
    EndAttachment();
    event_.Run(kDetachedEvent, PackAttachment(attachment));
    return;
  }
  ++next_sequence_;
  for (auto& part : *parts) {
    event_.Run(kMessagePartEvent, std::move(part));
  }
}

void DevToolsHost::EndAttachment() {
  attachment_ = 0;
  incoming_.Reset();
  if (!dispatching_) {
    DetachAgent();
  }
}

void DevToolsHost::DetachAgent() {
  if (auto agent = std::exchange(agent_, nullptr)) {
    agent->DetachClient(this);
  }
}

void DevToolsHost::DispatchProtocolMessage(
    content::DevToolsAgentHost* agent_host,
    base::span<const uint8_t> message) {
  if (attachment_ && agent_host == agent_.get()) {
    EmitMessage(base::as_string_view(message));
  }
}

void DevToolsHost::AgentHostClosed(content::DevToolsAgentHost* agent_host) {
  if (agent_host != agent_.get()) {
    return;
  }
  // Chromium has already detached this client.
  agent_ = nullptr;
  const auto attachment = std::exchange(attachment_, 0);
  incoming_.Reset();
  if (attachment) {
    event_.Run(kDetachedEvent, PackAttachment(attachment));
  }
}

bool DevToolsHost::IsTrusted() {
  return false;
}

bool DevToolsHost::MayReadLocalFiles() {
  return false;
}

bool DevToolsHost::MayWriteLocalFiles() {
  return false;
}

bool DevToolsHost::AllowUnsafeOperations() {
  return false;
}

bool DevToolsHost::UsesBinaryProtocol() {
  return false;
}

}  // namespace alloy::guest::devtools
