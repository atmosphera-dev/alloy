// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_DEVTOOLS_DEVTOOLS_HOST_H_
#define BRAVE_ALLOY_GUEST_DEVTOOLS_DEVTOOLS_HOST_H_

#include <cstdint>
#include <string>

#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "brave/alloy/guest/devtools/chunker.h"
#include "content/public/browser/devtools_agent_host_client.h"

namespace content {
class DevToolsAgentHost;
class WebContents;
}  // namespace content

namespace alloy::guest::devtools {

// The guest side of one view's private CDP channel. It attaches directly as a
// restricted Chromium DevTools client, so detaching ends the session and drops
// everything its domains had buffered. Lives on the browser UI sequence.
class DevToolsHost final : public content::DevToolsAgentHostClient {
 public:
  using AgentFactory =
      base::RepeatingCallback<scoped_refptr<content::DevToolsAgentHost>()>;
  // Queues one event for the app. It must not call back into this object.
  using Event =
      base::RepeatingCallback<void(std::string operation, std::string payload)>;

  DevToolsHost(AgentFactory agent, Event event);
  DevToolsHost(const DevToolsHost&) = delete;
  DevToolsHost& operator=(const DevToolsHost&) = delete;
  ~DevToolsHost() override;

  // The agent of |contents|'s page, or null once |contents| is gone.
  static AgentFactory AgentFor(content::WebContents* contents);

  // Runs one app call. False when it's malformed or can't be admitted.
  bool Call(const std::string& operation, const std::string& payload);
  // Detaches and refuses everything from now on. Idempotent.
  void Close();

  // content::DevToolsAgentHostClient:
  void DispatchProtocolMessage(content::DevToolsAgentHost* agent_host,
                               base::span<const uint8_t> message) override;
  void AgentHostClosed(content::DevToolsAgentHost* agent_host) override;
  bool IsTrusted() override;
  bool MayReadLocalFiles() override;
  bool MayWriteLocalFiles() override;
  bool AllowUnsafeOperations() override;
  bool UsesBinaryProtocol() override;

 private:
  bool Attach(const std::string& payload);
  bool SendPart(const std::string& payload);
  bool Detach(const std::string& payload);
  void Dispatch(const std::string& command);
  void EmitMessage(std::string_view message);
  // Forgets the attachment. The native session ends now, or right after the
  // command it's running returns.
  void EndAttachment();
  void DetachAgent();

  const AgentFactory agent_factory_;
  const Event event_;
  scoped_refptr<content::DevToolsAgentHost> agent_;
  // Zero while nothing is attached.
  uint64_t attachment_ = 0;
  uint64_t last_attachment_ = 0;
  uint64_t next_sequence_ = 1;
  CdpReassembler incoming_;
  bool dispatching_ = false;
  bool closed_ = false;
  base::WeakPtrFactory<DevToolsHost> weak_factory_{this};
};

}  // namespace alloy::guest::devtools

#endif  // BRAVE_ALLOY_GUEST_DEVTOOLS_DEVTOOLS_HOST_H_
