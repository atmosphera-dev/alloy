// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/devtools_host.h"

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/ref_counted_memory.h"
#include "base/strings/string_view_util.h"
#include "base/time/time.h"
#include "brave/alloy/guest/devtools/wire.h"
#include "content/public/browser/devtools_agent_host.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace alloy::guest::devtools {
namespace {

// Records what reaches Chromium, and can answer inside the dispatch.
class FakeAgent final : public content::DevToolsAgentHost {
 public:
  bool AttachClient(content::DevToolsAgentHostClient* client) override {
    if (refuse_attach) {
      return false;
    }
    client_ = client;
    return true;
  }
  bool DetachClient(content::DevToolsAgentHostClient* client) override {
    EXPECT_EQ(client_, client);
    EXPECT_FALSE(running_) << "detached under its own running command";
    client_ = nullptr;
    ++detached;
    return true;
  }
  void DispatchProtocolMessage(content::DevToolsAgentHostClient* client,
                               base::span<const uint8_t> message) override {
    EXPECT_EQ(client_, client);
    commands.emplace_back(base::as_string_view(message));
    running_ = true;
    if (on_command) {
      on_command();
    }
    running_ = false;
  }
  void Emit(std::string_view message) {
    client_->DispatchProtocolMessage(this, base::as_byte_span(message));
  }
  // Chromium drops its session first, then tells the client.
  void Lose() {
    std::exchange(client_, nullptr)->AgentHostClosed(this);
  }
  content::DevToolsAgentHostClient* client() { return client_; }

  std::string CreateIOStreamFromData(
      scoped_refptr<base::RefCountedMemory>) override { return {}; }
  bool IsAttached() override { return client_; }
  void InspectElement(content::RenderFrameHost*, int, int) override {}
  std::string GetId() override { return {}; }
  std::string GetParentId() override { return {}; }
  std::string GetOpenerId() override { return {}; }
  bool CanAccessOpener() override { return false; }
  std::string GetOpenerFrameId() override { return {}; }
  std::string GetParentFrameId() override { return {}; }
  content::WebContents* GetWebContents() override { return nullptr; }
  content::BrowserContext* GetBrowserContext() override { return nullptr; }
  content::StoragePartition* GetStoragePartition() override { return nullptr; }
  void DisconnectWebContents() override {}
  void ConnectWebContents(content::WebContents*) override {}
  std::string GetType() override { return {}; }
  std::string GetTitle() override { return {}; }
  std::string GetDescription() override { return {}; }
  GURL GetURL() override { return {}; }
  GURL GetFaviconURL() override { return {}; }
  std::string GetFrontendURL() override { return {}; }
  bool Activate() override { return false; }
  void Reload() override {}
  bool Close() override { return false; }
  base::TimeTicks GetLastActivityTime() override { return {}; }
  void ForceDetachAllSessions() override {}
  content::RenderProcessHost* GetProcessHost() override { return nullptr; }

  bool refuse_attach = false;
  int detached = 0;
  std::vector<std::string> commands;
  std::function<void()> on_command;

 private:
  ~FakeAgent() override = default;
  raw_ptr<content::DevToolsAgentHostClient> client_ = nullptr;
  bool running_ = false;
};

constexpr char kEvaluate[] =
    R"({"id":1,"method":"Runtime.evaluate","params":{"expression":"1"}})";

class GuestDevToolsHost : public testing::Test {
 protected:
  GuestDevToolsHost() {
    host_ = std::make_unique<DevToolsHost>(
        base::BindRepeating(
            [](GuestDevToolsHost* test) {
              return test->no_target_
                         ? nullptr
                         : scoped_refptr<content::DevToolsAgentHost>(
                               test->agent_);
            },
            base::Unretained(this)),
        base::BindRepeating(&GuestDevToolsHost::OnEvent,
                            base::Unretained(this)));
  }
  void OnEvent(std::string operation, std::string payload) {
    events_.push_back(operation);
    if (operation != kMessagePartEvent) {
      return;
    }
    const auto part = UnpackMessagePart(payload);
    ASSERT_TRUE(part);
    std::string message;
    const auto status = reassembler_.Push(part->chunk, &message);
    ASSERT_NE(CdpReassembler::Status::kInvalid, status);
    if (status == CdpReassembler::Status::kComplete) {
      messages_.push_back(std::move(message));
    }
  }
  bool Attach(uint64_t attachment = 1) {
    return host_->Call(kAttachOperation, PackAttachment(attachment));
  }
  bool Send(const std::string& command, uint64_t attachment = 1) {
    const auto parts = PackMessage(attachment, ++sequence_, command);
    bool ok = parts.has_value();
    for (size_t i = 0; ok && i < parts->size(); ++i) {
      ok = host_->Call(kSendPartOperation, (*parts)[i]);
    }
    return ok;
  }

  const scoped_refptr<FakeAgent> agent_ = base::MakeRefCounted<FakeAgent>();
  bool no_target_ = false;
  uint64_t sequence_ = 0;
  CdpReassembler reassembler_;
  std::vector<std::string> events_;
  std::vector<std::string> messages_;
  std::unique_ptr<DevToolsHost> host_;
};

TEST_F(GuestDevToolsHost, AttachesAsARestrictedJsonClient) {
  ASSERT_TRUE(Attach());
  auto* client = agent_->client();
  ASSERT_TRUE(client);
  EXPECT_FALSE(client->IsTrusted());
  EXPECT_FALSE(client->MayReadLocalFiles());
  EXPECT_FALSE(client->MayWriteLocalFiles());
  EXPECT_FALSE(client->AllowUnsafeOperations());
  EXPECT_FALSE(client->UsesBinaryProtocol());
}

TEST_F(GuestDevToolsHost, AllowedCommandsPassAndRefusalsNeverReachChromium) {
  EXPECT_FALSE(Send(kEvaluate));  // Not attached.
  ASSERT_TRUE(Attach());
  agent_->on_command = [this] { agent_->Emit(R"({"id":1,"result":{}})"); };
  EXPECT_TRUE(Send(kEvaluate));
  EXPECT_EQ(std::vector<std::string>{kEvaluate}, agent_->commands);
  ASSERT_EQ(1u, messages_.size());
  for (const char* refused :
       {R"({"id":2,"method":"Input.dispatchMouseEvent"})",
        R"({"id":2,"method":"DOM.setFileInputFiles"})",
        R"({"id":2,"method":"Browser.close"})",
        R"({"id":2,"method":"Runtime.enable","sessionId":"child"})",
        "not json"}) {
    messages_.clear();
    EXPECT_TRUE(Send(refused)) << refused;
    ASSERT_EQ(1u, messages_.size()) << refused;
    const auto reply =
        base::JSONReader::ReadDict(messages_[0], base::JSON_PARSE_RFC);
    ASSERT_TRUE(reply);
    EXPECT_TRUE(reply->FindDict("error")) << refused;
  }
  EXPECT_EQ(1u, agent_->commands.size());
}

TEST_F(GuestDevToolsHost, ChromiumGetsOnlyTheRebuiltCommand) {
  ASSERT_TRUE(Attach());
  constexpr char kEnable[] = R"({"id":1,"method":"Runtime.enable"})";
  const std::vector<std::pair<std::string, std::string>> cases = {
      // Two readings of one text: only the one that was checked goes on.
      {R"({"id":1,"method":"Browser.close","method":"Runtime.enable"})",
       kEnable},
      {R"({"id":1,"\u006dethod":"Browser.close","method":"Runtime.enable"})",
       kEnable},
      {R"({"id":9,"id":1,"method":"Runtime.enable"})", kEnable},
      {R"({"id":1,"method":"Runtime.enable","sessionId":"x","sessionId":""})",
       kEnable},
      {R"({"id":1,"method":"Runtime.enable","sessionId":null})", kEnable},
      {R"({"id":1,"method":"Runtime.evaluate","params":{"expression":"2"},)"
       R"("params":{"expression":"1"}})",
       kEvaluate},
      {R"({ "params" : {"\u0065xpression":"\u0031"}, )"
       R"("m\u0065thod":"Runtime.\u0065valuate", "\u0069d" : 1 })",
       kEvaluate},
  };
  for (const auto& [sent, dispatched] : cases) {
    agent_->commands.clear();
    EXPECT_TRUE(Send(sent));
    EXPECT_EQ(std::vector<std::string>{dispatched}, agent_->commands) << sent;
  }
  agent_->commands.clear();
  for (const char* refused :
       {R"({"id":1,"method":"Runtime.enable","method":"Browser.close"})",
        R"({"id":1,"method":"Runtime.enable","m\u0065thod":"Browser.close"})",
        R"({"id":1,"method":"Runtime.enable","sessionId":"","sessionId":"x"})",
        R"({"id":1,"method":"Runtime.enable","s\u0065ssionId":"x"})",
        R"({"id":1,"method":"Runtime.enable","params":{},"params":[]})",
        R"({"id":1,"method":"Runtime.enable","extra":1})"}) {
    messages_.clear();
    EXPECT_TRUE(Send(refused)) << refused;
    EXPECT_EQ(1u, messages_.size()) << refused;
  }
  EXPECT_TRUE(agent_->commands.empty());
}

TEST_F(GuestDevToolsHost, LargeMessagesTravelInOrderedParts) {
  ASSERT_TRUE(Attach());
  const std::string large(3 * kDefaultCdpChunkSize, 'p');
  agent_->Emit(large);
  agent_->Emit("small");
  EXPECT_EQ((std::vector<std::string>{large, "small"}), messages_);
  EXPECT_EQ(4u, events_.size());
}

TEST_F(GuestDevToolsHost, MalformedCallsFailWithoutEffect) {
  EXPECT_FALSE(host_->Call(kAttachOperation, "zero"));
  EXPECT_FALSE(host_->Call("unknown", ""));
  ASSERT_TRUE(Attach(2));
  EXPECT_FALSE(Attach(3));  // One attachment at a time.
  EXPECT_FALSE(host_->Call(kSendPartOperation, "not a part"));
  EXPECT_FALSE(Send(kEvaluate, /*attachment=*/1));
  std::string part;
  ASSERT_TRUE(PackMessagePart({2, {50, 9, 4, "gap"}}, &part));
  EXPECT_FALSE(host_->Call(kSendPartOperation, part));
  EXPECT_FALSE(host_->Call(kDetachOperation, PackAttachment(1)));
  EXPECT_TRUE(agent_->commands.empty());
  EXPECT_TRUE(events_.empty());
  EXPECT_TRUE(agent_->client());
}

TEST_F(GuestDevToolsHost, DetachEndsTheSessionAndAllowsANewOne) {
  ASSERT_TRUE(Attach(1));
  EXPECT_TRUE(host_->Call(kDetachOperation, PackAttachment(1)));
  EXPECT_EQ(1, agent_->detached);
  EXPECT_FALSE(Send(kEvaluate));
  EXPECT_FALSE(Attach(1));  // Attachment numbers are never reused.
  EXPECT_TRUE(Attach(2));
  EXPECT_TRUE(Send(kEvaluate, 2));
  EXPECT_EQ(1u, agent_->commands.size());
}

TEST_F(GuestDevToolsHost, RefusedOrMissingTargetsFailTheAttach) {
  agent_->refuse_attach = true;
  EXPECT_FALSE(Attach(1));
  agent_->refuse_attach = false;
  no_target_ = true;
  EXPECT_FALSE(Attach(2));
  no_target_ = false;
  EXPECT_TRUE(Attach(3));
}

TEST_F(GuestDevToolsHost, TargetLossIsReportedOnce) {
  ASSERT_TRUE(Attach());
  agent_->Lose();
  EXPECT_EQ(std::vector<std::string>{kDetachedEvent}, events_);
  EXPECT_FALSE(Send(kEvaluate));
  host_->Close();
  EXPECT_EQ(0, agent_->detached);  // Chromium had already detached it.
  EXPECT_EQ(1u, events_.size());
}

TEST_F(GuestDevToolsHost, CloseIsFinalAndSilent) {
  ASSERT_TRUE(Attach());
  host_->Close();
  host_->Close();
  EXPECT_EQ(1, agent_->detached);
  EXPECT_FALSE(Attach(2));
  EXPECT_TRUE(events_.empty());
}

TEST_F(GuestDevToolsHost, CloseInsideACommandWaitsForItToReturn) {
  ASSERT_TRUE(Attach());
  agent_->on_command = [this] {
    host_->Close();
    agent_->Emit("after close");
  };
  EXPECT_TRUE(Send(kEvaluate));
  EXPECT_EQ(1, agent_->detached);
  EXPECT_FALSE(agent_->client());
  EXPECT_TRUE(events_.empty());
}

TEST_F(GuestDevToolsHost, TargetLossInsideACommandIsReported) {
  ASSERT_TRUE(Attach());
  agent_->on_command = [this] { agent_->Lose(); };
  EXPECT_TRUE(Send(kEvaluate));
  EXPECT_EQ(std::vector<std::string>{kDetachedEvent}, events_);
  EXPECT_EQ(0, agent_->detached);
  EXPECT_TRUE(Attach(2));
}

TEST_F(GuestDevToolsHost, DestructionDetaches) {
  ASSERT_TRUE(Attach());
  host_.reset();
  EXPECT_EQ(1, agent_->detached);
}

}  // namespace
}  // namespace alloy::guest::devtools
