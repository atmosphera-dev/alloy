// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/file_system_access/alloy_guest_file_capability.h"
#include "content/browser/file_system_access/alloy_guest_uploads.h"
#include "content/browser/file_system_access/alloy_guest_files.h"
#include "content/browser/file_system_access/alloy_guest_file_binding.h"
#include "content/browser/file_system_access/fixed_file_system_access_permission_grant.h"
#include "cef/libcef/browser/osr/alloy_guest_drag_sequence.h"
#include <fcntl.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <thread>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <unistd.h>
#include "base/files/file_util.h"
#include "base/files/scoped_file.h"
#include "base/files/scoped_temp_dir.h"
#include "base/memory/raw_ptr.h"
#include "base/task/thread_pool.h"
#include "base/task/bind_post_task.h"
#include "base/task/single_thread_task_runner.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/json/json_writer.h"
#include "base/json/json_reader.h"
#include "base/run_loop.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/run_until.h"
#include "base/test/test_future.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/integration/integration_client.h"
#include "brave/alloy/guest/integration/native_requests.h"
#include "brave/alloy/guest/session/view_referee.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "components/file_access/scoped_file_access.h"
#include "components/file_access/scoped_file_access_delegate.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/browser/browser_task_traits.h"
#include "content/public/browser/render_process_host.h"
#include "content/browser/blob_storage/file_backed_blob_factory_frame_impl.h"
#include "content/browser/security/cpsp/child_process_security_policy_impl.h"
#include "content/browser/renderer_host/render_frame_host_impl.h"
#include "content/browser/renderer_host/data_transfer_util.h"
#include "content/browser/web_contents/file_chooser_impl.h"
#include "content/public/test/test_utils.h"
#include "mojo/public/cpp/bindings/associated_remote.h"
#include "mojo/public/cpp/system/data_pipe_drainer.h"
#include "third_party/blink/public/mojom/blob/blob.mojom.h"
#include "third_party/blink/public/mojom/blob/data_element.mojom.h"
#include "third_party/blink/public/mojom/drag/drag.mojom.h"
#include "third_party/blink/public/mojom/file_system_access/file_system_access_data_transfer_token.mojom.h"
#include "content/public/test/web_contents_tester.h"
#include "storage/browser/file_system/file_system_context.h"
#include "storage/browser/file_system/external_mount_points.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::integration {
namespace {
using Cap = content::AlloyGuestFileCapability;
using Metadata = content::AlloyGuestFileMetadata;
Metadata Entry() {
  return {base::UnguessableToken::Create().ToString(), base::UnguessableToken::Create().ToString(),
          "selected.txt", "text/plain", 6, 1234, false, true, true};
}
Cap::Result EntriesResult(const std::vector<Metadata>& selected) {
  base::ListValue entries;
  for (const auto& meta : selected) {
    base::DictValue entry;
    entry.Set("capability", meta.capability); entry.Set("identity", meta.identity);
    entry.Set("name", meta.name); entry.Set("mime", meta.mime);
    entry.Set("size", std::to_string(meta.size)); entry.Set("modified-ms", std::to_string(meta.modified_ms));
    entry.Set("directory", meta.directory); entry.Set("readable", meta.readable); entry.Set("writable", meta.writable);
    base::ListValue ancestors;
    for (const auto& ancestor : meta.ancestors) ancestors.Append(ancestor);
    entry.Set("ancestors", std::move(ancestors)); entries.Append(std::move(entry));
  }
  base::DictValue body; body.Set("entries", std::move(entries));
  content::AlloyGuestIntegrationData result; result.details.Set("status", "ok");
  std::string bytes; EXPECT_TRUE(base::JSONWriter::Write(body, &bytes)); result.bytes.push_back(bytes);
  return result;
}
class FileProvider final : public content::AlloyGuestIntegration {
 public:
  std::vector<Metadata> selected;
  int reads = 0;
  bool live = true;
  std::vector<base::OnceClosure> retired;
  std::vector<std::string> releases;
  base::RepeatingClosure on_release;
  bool defer_entries = false;
  Reply pending_entries;
  void CompleteEntries() { std::move(pending_entries).Run(EntriesResult(selected)); }
  void Request(content::RenderFrameHost*, Operation operation,
    content::AlloyGuestIntegrationData data, Reply reply) override {
    const auto* requested = data.details.FindString("operation");
    if (operation == Operation::kSelectFiles || (requested && (*requested == "entries" ||
        *requested == "child-entry" || *requested == "child-file" ||
        *requested == "child-directory" || *requested == "open-write"))) {
      if (defer_entries) pending_entries = std::move(reply);
      else std::move(reply).Run(EntriesResult(selected));
      return;
    }
    EXPECT_EQ(operation, Operation::kFileRead);
    EXPECT_TRUE(data.admitted && data.admitted.Run());
    content::AlloyGuestIntegrationData result;
    result.details.Set("status", "ok");
    if (*data.details.FindString("operation") == "read") {
      ++reads;
      uint64_t offset = 0, length = 0;
      EXPECT_TRUE(base::StringToUint64(*data.details.FindString("offset"), &offset));
      EXPECT_TRUE(base::StringToUint64(*data.details.FindString("length"), &length));
      result.bytes.push_back(std::string("abcdef").substr(offset, length));
    } else {
      base::DictValue metadata; metadata.Set("size", "6"); metadata.Set("modified-ms", "1234");
      std::string body; EXPECT_TRUE(base::JSONWriter::Write(metadata, &body));
      result.bytes.push_back(body);
    }
    std::move(reply).Run(std::move(result));
  }
  base::RepeatingCallback<bool()> CaptureAdmission(content::RenderFrameHost*, bool) override {
    return base::BindRepeating([](bool* live) { return *live; }, &live);
  }
  base::RepeatingCallback<bool()> CaptureLifetime(content::RenderFrameHost* original,
      base::OnceClosure callback) override {
    retired.push_back(std::move(callback)); return CaptureAdmission(original, true);
  }
  void RetireFile(const std::string& capability) override {
    releases.push_back(capability);
    if (on_release) on_release.Run();
  }
  void Revoke() {
    live = false; auto callbacks = std::move(retired);
    for (auto& callback : callbacks) std::move(callback).Run();
  }
};
class GuestNativeFilesTest : public ChromeRenderViewHostTestHarness {};

// Real app objects: MakeClient alone issues their wire tokens. Destruction must
// happen on the same serialized callback sequence that read their metadata.
class JoinedFile final : public AlloyGuestFile {
 public:
  using OperationCallback = base::RepeatingCallback<void(CefRefPtr<AlloyGuestFileOperation>)>;
  JoinedFile(Metadata metadata, OperationCallback operation,
      base::RepeatingCallback<void(std::string, bool)> destroyed, std::atomic<int>* getters)
      : metadata_(std::move(metadata)), operation_(std::move(operation)),
        destroyed_(std::move(destroyed)), getters_(getters) {}
  CefString GetIdentifier() override {
    callback_thread_ = std::this_thread::get_id();
    return metadata_.identity;
  }
  void GetAncestorIdentifiers(std::vector<CefString>& output) override {
    for (const auto& ancestor : metadata_.ancestors) output.emplace_back(ancestor);
  }
  CefString GetName() override { return metadata_.name; }
  bool IsDirectory() override { return metadata_.directory; }
  bool CanRead() override { ++*getters_; return metadata_.readable; }
  bool CanWrite() override { ++*getters_; return metadata_.writable; }
  uint64_t GetSize() override { return metadata_.size; }
  int64_t GetModifiedTimeMs() override { return metadata_.modified_ms; }
  CefString GetMimeType() override { return metadata_.mime; }
  void OnOperation(CefRefPtr<AlloyGuestFileOperation> operation) override {
    EXPECT_EQ(callback_thread_, std::this_thread::get_id());
    operation_.Run(std::move(operation));
  }
 private:
  ~JoinedFile() override {
    destroyed_.Run(metadata_.name, callback_thread_ == std::this_thread::get_id());
  }
  const Metadata metadata_;
  const OperationCallback operation_;
  const base::RepeatingCallback<void(std::string, bool)> destroyed_;
  const raw_ptr<std::atomic<int>> getters_;  // How often a permission was asked for.
  std::thread::id callback_thread_;
  IMPLEMENT_REFCOUNTING(JoinedFile);
};

class JoinedFileHandler final : public AlloyGuestIntegrationHandler {
 public:
  JoinedFileHandler(base::RepeatingCallback<void(CefRefPtr<AlloyGuestFileSelection>)> selection,
      base::RepeatingCallback<void(std::string)> ended, base::RepeatingClosure barrier)
      : selection_(std::move(selection)), ended_(std::move(ended)), barrier_(std::move(barrier)) {}
  void OnFileSelection(CefRefPtr<AlloyGuestFileSelection> request) override {
    selection_.Run(std::move(request));
  }
  void OnRequestEnded(uint64_t, const CefString& reason) override { ended_.Run(reason.ToString()); }
  void OnFullscreenChanged(uint64_t, uint64_t, bool) override { barrier_.Run(); }
  void OnDownloadProgress(const CefString&, const CefString&, int64_t, int64_t) override {}
  void OnClipboardRequest(CefRefPtr<AlloyGuestClipboardRequest>) override { ADD_FAILURE(); }
  void OnMenuRequest(CefRefPtr<AlloyGuestMenuRequest>) override { ADD_FAILURE(); }
  void OnDragRequest(CefRefPtr<AlloyGuestDragRequest>) override { ADD_FAILURE(); }
  void OnFullscreenRequest(CefRefPtr<AlloyGuestFullscreenRequest>) override { ADD_FAILURE(); }
  void OnDragOperationChanged(int, uint64_t) override {}
  void OnUnavailable() override { ADD_FAILURE() << "Joined file transport unavailable"; }
  void OnClosed() override {}
 private:
  const base::RepeatingCallback<void(CefRefPtr<AlloyGuestFileSelection>)> selection_;
  const base::RepeatingCallback<void(std::string)> ended_;
  const base::RepeatingClosure barrier_;
  IMPLEMENT_REFCOUNTING(JoinedFileHandler);
};

class GuestJoinedFilesTest : public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();
    site_records::RequestContextPolicy::AttachMemory(*profile());
    content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
    ui_ = base::SingleThreadTaskRunner::GetCurrentDefault();
    requests_ = std::make_unique<NativeRequests>(owner_,
        [this](Owner owner, std::string operation, std::string payload) {
          RecordNativeEvent(owner, std::move(operation), std::move(payload));
        }, [](Owner) { return true; }, [] { return 42u; }, [] { return 5u; },
        NativeRequests::UiDispatch(), std::make_shared<ViewReferee>(owner_.view));
    requests_->Bind(web_contents());
    ExtensionEndpoint endpoint;
    endpoint.attach = [this](Feature, std::shared_ptr<ExtensionSink> sink) {
      sink_ = std::move(sink); sink_->OwnerChanged(owner_); return true;
    };
    endpoint.call = [this](Feature, std::string operation, std::string payload, ExtensionCompletion reply) {
      return QueueCall(owner_, std::move(operation), std::move(payload), std::move(reply));
    };
    endpoint.owned_call = [this](Feature, Owner owner, std::string operation,
        std::string payload, ExtensionCompletion reply) {
      return QueueCall(owner, std::move(operation), std::move(payload), std::move(reply));
    };
    endpoint.interact = [this](Feature, Owner owner, std::string operation, stream::InteractionData action) {
      action.id = ++next_action_;
      const auto id = action.id;
      std::string payload;
      if (!stream::PackInteraction(action, &payload) || !QueueCall(owner, std::move(operation),
          std::move(payload), [](ProviderResult result, uint64_t, std::string) {
            EXPECT_EQ(ProviderResult::kOk, result);
          })) return uint64_t{0};
      return id;
    };
    endpoint.shared_state = [this](Feature, std::function<std::shared_ptr<ExtensionClientState>()> make) {
      if (!session_state_) session_state_ = make();
      return session_state_;
    };
    client_ = MakeClient(std::move(endpoint));
    handler_ = new JoinedFileHandler(
        base::BindPostTask(ui_, selections_.GetRepeatingCallback()),
        base::BindPostTask(ui_, base::BindRepeating(&GuestJoinedFilesTest::RecordAppEnding,
            base::Unretained(this))),
        base::BindPostTask(ui_, barrier_.GetRepeatingCallback()));
    ASSERT_TRUE(client_->Start(handler_));
    ASSERT_TRUE(started_.Wait());
  }
  void TearDown() override {
    // All tested outcomes are asserted before this terminal cleanup. Pump UI
    // before Wait, since client uploads may have queued native calls there.
    requests_->Close();
    sink_->Retire();
    base::RunLoop().RunUntilIdle();
    sink_->Wait();
    base::RunLoop().RunUntilIdle();
    client_ = nullptr; handler_ = nullptr; sink_.reset(); requests_.reset();
    ChromeRenderViewHostTestHarness::TearDown();
  }
  bool QueueCall(Owner owner, std::string operation, std::string payload, ExtensionCompletion reply) {
    return ui_->PostTask(FROM_HERE, base::BindOnce(&GuestJoinedFilesTest::DispatchCall,
        base::Unretained(this), owner, std::move(operation), std::move(payload), std::move(reply)));
  }
  void DispatchCall(Owner owner, std::string operation, std::string payload, ExtensionCompletion reply) {
    const bool start = operation == "start";
    requests_->Call(owner, operation, payload,
        [this, start, reply = std::move(reply)](ProviderResult result, std::string response) mutable {
          reply(result, 42, std::move(response));
          if (start) { EXPECT_EQ(ProviderResult::kOk, result); started_.SetValue(); }
        });
  }
  void RecordNativeEvent(Owner owner, std::string operation, std::string payload) {
    if (operation == stream::kInteractionOperation) {
      // Session::Client routes shared action receipts before feature sinks.
      // The integration client accepts requests/notifications, not receipts.
      stream::InteractionData receipt;
      ASSERT_TRUE(stream::UnpackInteraction(payload, &receipt));
      EXPECT_NE(0u, receipt.id);
      EXPECT_EQ("accepted", receipt.outcome);
      return;
    }
    bool completed = false;
    if (operation == "request-ended") {
      std::vector<std::string> fields;
      ASSERT_TRUE(UnpackFields(payload, 2, &fields));
      native_endings_.push_back(fields[1]);
      completed = fields[1] == "completed";
    } else if (operation == "file-retired") {
      auto details = base::JSONReader::ReadDict(payload, base::JSON_PARSE_RFC);
      ASSERT_TRUE(details);
      const auto* token = details->FindString("capability");
      ASSERT_TRUE(token);
      ++releases_[*token];
    }
    sink_->Event(owner, std::move(operation), std::move(payload));
    // NativeRequests has validated and emitted completed, but its real native
    // reply wrapper has not run yet. Exercise that precise admission boundary.
    if (completed && after_completed_) std::move(after_completed_).Run();
  }
  void RecordAppEnding(std::string reason) { app_endings_.push_back(std::move(reason)); }
  void RecordDestruction(std::string name, bool callback_sequence) {
    EXPECT_TRUE(callback_sequence) << name;
    ++destroyed_[name];
  }
  void FlushClient() {
    // A FIFO callback barrier only. File issuance, completion and retirement
    // above are all actual NativeRequests events, never synthesized here.
    sink_->Event(owner_, "fullscreen-changed", R"({"generation":"5","fullscreen":false})");
    ASSERT_TRUE(barrier_.WaitAndClear());
    EXPECT_EQ(native_endings_, app_endings_);
  }
  CefRefPtr<AlloyGuestFile> AppFile(Metadata metadata) {
    return new JoinedFile(std::move(metadata), base::BindPostTask(ui_, operations_.GetRepeatingCallback()),
        base::BindPostTask(ui_, base::BindRepeating(&GuestJoinedFilesTest::RecordDestruction,
            base::Unretained(this))), &getters_);
  }
  // Another view of the session, with a worker of its own, in which the app selected |entry|.
  // Its guest only takes what the client sends. Returns the token, and the view to retire.
  std::pair<std::string, std::shared_ptr<ExtensionSink>> SelectInAnotherView(const Metadata& entry) {
    const Owner owner{2, 1, 1, 1};
    base::test::TestFuture<std::string> entries;
    base::test::TestFuture<CefRefPtr<AlloyGuestFileSelection>> selection;
    std::shared_ptr<ExtensionSink> sink;
    ExtensionEndpoint endpoint;
    endpoint.attach = [&](Feature, std::shared_ptr<ExtensionSink> attached) {
      sink = std::move(attached); sink->OwnerChanged(owner); return true;
    };
    endpoint.call = [](Feature, std::string, std::string, ExtensionCompletion) { return true; };
    endpoint.owned_call = [ui = ui_, sent = base::BindPostTask(ui_, entries.GetRepeatingCallback())](
        Feature, Owner, std::string operation, std::string payload, ExtensionCompletion reply) {
      if (operation == "append") { sent.Run(std::move(payload)); return true; }
      return ui->PostTask(FROM_HERE, base::BindOnce(
          [](ExtensionCompletion reply) { reply(ProviderResult::kOk, 42, {}); }, std::move(reply)));
    };
    endpoint.shared_state = [this](Feature, std::function<std::shared_ptr<ExtensionClientState>()>) {
      return session_state_;
    };
    auto client = MakeClient(std::move(endpoint));
    EXPECT_TRUE(client->Start(new JoinedFileHandler(
        base::BindPostTask(ui_, selection.GetRepeatingCallback()), base::DoNothing(), base::DoNothing())));
    std::string request;
    EXPECT_TRUE(PackFields({"1", "select-files", R"({"mode":"open","generation":"5"})", "0", ""}, &request));
    sink->Event(owner, "request", std::move(request));
    EXPECT_TRUE(selection.Take()->Complete({AppFile(entry)}, "joined-files", 7));
    std::vector<std::string> fields;
    EXPECT_TRUE(UnpackFields(entries.Take(), 4, &fields));
    const auto body = base::JSONReader::ReadDict(fields[3], base::JSON_PARSE_RFC);
    const auto* token = body ? (*body->FindList("entries"))[0].GetDict().FindString("capability") : nullptr;
    EXPECT_TRUE(token);
    return {token ? *token : std::string(), std::move(sink)};
  }
  std::optional<Cap::Entries> Select(const std::vector<Metadata>& entries) {
    base::test::TestFuture<std::optional<Cap::Entries>> selected;
    base::DictValue details; details.Set("mode", "open-multiple");
    Cap::Select(web_contents()->GetPrimaryMainFrame(), std::move(details), selected.GetCallback());
    if (!selections_.Wait()) return std::nullopt;
    auto request = selections_.Take();
    std::vector<CefRefPtr<AlloyGuestFile>> files;
    for (const auto& entry : entries) files.push_back(AppFile(entry));
    EXPECT_TRUE(request->Complete(files, "joined-files", 7));
    files.clear(); request = nullptr;
    return selected.Take();
  }
  scoped_refptr<Cap> Root() {
    auto metadata = Entry(); metadata.name = "root"; metadata.directory = true; metadata.size = 0;
    auto selected = Select({metadata});
    if (!selected || selected->size() != 1) return nullptr;
    return selected->front();
  }
  Cap::Result Reply(scoped_refptr<Cap> parent, std::string operation,
      const std::vector<Metadata>& entries, base::RepeatingCallback<bool()> extra = {}) {
    base::test::TestFuture<Cap::Result> result;
    parent->Call(operation, {}, {}, result.GetCallback(), std::move(extra));
    if (!operations_.Wait()) return std::nullopt;
    auto request = operations_.Take();
    EXPECT_EQ(operation, request->GetKind().ToString());
    std::vector<CefRefPtr<AlloyGuestFile>> files;
    for (const auto& entry : entries) files.push_back(AppFile(entry));
    EXPECT_TRUE(request->CompleteEntries(files));
    files.clear(); request = nullptr;
    return result.Take();
  }
  // What a guest can send that keeps none of its own rules: no Cap checks this.
  // Returns the status the native side gets, and "asked" if the app was called.
  std::string Forge(const std::string& capability, const std::string& operation, base::DictValue details = {}) {
    details.Set("operation", operation); details.Set("capability", capability);
    content::AlloyGuestIntegrationData data; data.details = std::move(details);
    base::test::TestFuture<Cap::Result> result;
    auto* original = web_contents()->GetPrimaryMainFrame();
    content::AlloyGuestIntegration::Get(original)->Request(original,
        content::AlloyGuestIntegration::Operation::kFileWrite, std::move(data), result.GetCallback());
    if (!base::test::RunUntil([&] { return result.IsReady() || operations_.IsReady(); })) return "no answer";
    if (operations_.IsReady()) {
      operations_.Take()->Fail("aborted");
      EXPECT_TRUE(result.Wait());
      return "asked";
    }
    const auto reply = result.Take();
    const auto* status = reply ? reply->details.FindString("status") : nullptr;
    return status ? *status : "none";
  }
  std::vector<std::string> Tokens(const Cap::Result& result) {
    std::vector<std::string> tokens;
    auto body = Cap::Body(result);
    if (!body) return tokens;
    const auto* entries = body->FindList("entries");
    if (!entries) return tokens;
    for (const auto& entry : *entries) {
      const auto* token = entry.GetDict().FindString("capability");
      if (token) tokens.push_back(*token);
    }
    return tokens;
  }
  void ExpectReleased(const std::vector<std::string>& tokens) {
    for (const auto& token : tokens) EXPECT_EQ(1u, releases_[token]) << token;
  }
  void ReleaseRoot(scoped_refptr<Cap>& root) {
    const auto token = root->metadata().capability;
    root.reset(); FlushClient(); ExpectReleased({token});
    EXPECT_EQ(1u, destroyed_["root"]);
  }
  Owner owner_{1, 1, 1, 1};
  scoped_refptr<base::SingleThreadTaskRunner> ui_;
  std::unique_ptr<NativeRequests> requests_;
  std::shared_ptr<ExtensionSink> sink_;
  CefRefPtr<AlloyGuestIntegration> client_;
  CefRefPtr<JoinedFileHandler> handler_;
  base::test::TestFuture<void> started_, barrier_;
  base::test::TestFuture<CefRefPtr<AlloyGuestFileSelection>> selections_;
  base::test::TestFuture<CefRefPtr<AlloyGuestFileOperation>> operations_;
  std::atomic<uint64_t> next_action_{0};
  std::atomic<int> getters_{0};
  std::shared_ptr<ExtensionClientState> session_state_;
  std::map<std::string, unsigned> releases_, destroyed_;
  std::vector<std::string> native_endings_, app_endings_;
  base::OnceClosure after_completed_;
};

TEST_F(GuestJoinedFilesTest, RetainedRejectedReplyReleasesIssuedObjectsIncludingTail) {
  auto root = Root(); ASSERT_TRUE(root);
  const auto document = root->original()->GetWeakDocumentPtr();
  auto first = Entry(), conflict = Entry(), tail = Entry();
  first.name = "first"; conflict.name = "conflict"; tail.name = "tail";
  conflict.identity = root->metadata().identity;
  conflict.directory = true; conflict.size = 0;
  conflict.ancestors = {base::UnguessableToken::Create().ToString()};
  auto result = Reply(root, "entries", {first, conflict, tail});
  ASSERT_TRUE(result);
  const auto tokens = Tokens(result); ASSERT_EQ(3u, tokens.size());
  FlushClient(); EXPECT_TRUE(destroyed_.empty());
  EXPECT_FALSE(root->Children(result));
  FlushClient();
  EXPECT_TRUE(result);  // Failure drains custody even with this response alive.
  ExpectReleased(tokens);
  EXPECT_EQ(1u, destroyed_["first"]); EXPECT_EQ(1u, destroyed_["conflict"]);
  EXPECT_EQ(1u, destroyed_["tail"]); EXPECT_EQ(0u, destroyed_["root"]);
  EXPECT_TRUE(document.AsRenderFrameHostIfValid()); EXPECT_TRUE(root->Admitted());
  EXPECT_EQ((std::vector<std::string>{"completed", "completed"}), app_endings_);
  result.reset(); FlushClient(); ExpectReleased(tokens);
  EXPECT_EQ(3u, releases_.size());
  ReleaseRoot(root);
}

TEST_F(GuestJoinedFilesTest, DroppingUndecodedResponseReleasesWholeBatch) {
  auto root = Root(); ASSERT_TRUE(root);
  const auto document = root->original()->GetWeakDocumentPtr();
  auto first = Entry(), second = Entry(); first.name = "first"; second.name = "second";
  auto result = Reply(root, "entries", {first, second});
  ASSERT_TRUE(result);
  const auto tokens = Tokens(result); ASSERT_EQ(2u, tokens.size());
  FlushClient(); EXPECT_TRUE(destroyed_.empty()); EXPECT_TRUE(releases_.empty());
  result.reset();  // Deliberately never call Children or DecodeEntries.
  FlushClient(); ExpectReleased(tokens);
  EXPECT_EQ(1u, destroyed_["first"]); EXPECT_EQ(1u, destroyed_["second"]);
  EXPECT_EQ(0u, destroyed_["root"]);
  EXPECT_TRUE(document.AsRenderFrameHostIfValid()); EXPECT_TRUE(root->Admitted());
  ReleaseRoot(root);
}

TEST_F(GuestJoinedFilesTest, WrapperReleasesCompletedReplyAfterOperationAdmissionEnds) {
  auto root = Root(); ASSERT_TRUE(root);
  bool admitted = true;
  auto first = Entry(), tail = Entry(); first.name = "first"; tail.name = "tail";
  after_completed_ = base::BindOnce([](bool* admitted) { *admitted = false; }, &admitted);
  auto result = Reply(root, "entries", {first, tail},
      base::BindRepeating([](bool* admitted) { return *admitted; }, &admitted));
  EXPECT_FALSE(result); FlushClient();
  EXPECT_EQ(1u, destroyed_["first"]); EXPECT_EQ(1u, destroyed_["tail"]);
  EXPECT_EQ(2u, releases_.size());
  for (const auto& [token, count] : releases_) EXPECT_EQ(1u, count);
  EXPECT_EQ((std::vector<std::string>{"completed", "completed"}), app_endings_);
  EXPECT_TRUE(root->Admitted()); EXPECT_EQ(0u, destroyed_["root"]);
  ReleaseRoot(root);
}

TEST_F(GuestJoinedFilesTest, NavigationBetweenCompletedAndWrapperCannotAuthorizeReplacement) {
  auto root = Root(); ASSERT_TRUE(root);
  const auto document = root->original()->GetWeakDocumentPtr();
  auto first = Entry(), tail = Entry(); first.name = "first"; tail.name = "tail";
  after_completed_ = base::BindOnce([](content::WebContents* contents) {
    content::WebContentsTester::For(contents)->NavigateAndCommit(GURL("https://replacement.test/"));
  }, web_contents());
  auto result = Reply(root, "entries", {first, tail});
  EXPECT_FALSE(result); FlushClient();
  EXPECT_FALSE(root->Admitted());
  EXPECT_NE(document.AsRenderFrameHostIfValid(), web_contents()->GetPrimaryMainFrame());
  EXPECT_EQ(1u, destroyed_["first"]); EXPECT_EQ(1u, destroyed_["tail"]);
  EXPECT_EQ(1u, destroyed_["root"]); EXPECT_EQ(3u, releases_.size());
  ++owner_.document; requests_->SetOwner(owner_); sink_->OwnerChanged(owner_);
  base::test::TestFuture<Cap::Result> denied;
  root->Call("entries", {}, {}, denied.GetCallback());
  EXPECT_FALSE(denied.Take());
  auto fresh = Entry(); fresh.name = "replacement";
  auto selected = Select({fresh}); ASSERT_TRUE(selected); ASSERT_EQ(1u, selected->size());
  EXPECT_TRUE(selected->front()->Admitted());
  EXPECT_EQ(web_contents()->GetPrimaryMainFrame(), selected->front()->original());
  root.reset(); FlushClient();
  for (const auto& [token, count] : releases_) EXPECT_EQ(1u, count);
  EXPECT_EQ(0u, destroyed_["replacement"]);
  const auto fresh_token = selected->front()->metadata().capability;
  selected.reset(); FlushClient(); ExpectReleased({fresh_token});
  EXPECT_EQ(1u, destroyed_["replacement"]);
}

TEST_F(GuestJoinedFilesTest, AcceptedMultiSelectRetiresExactlyOnceOnActualNavigation) {
  auto first = Entry(), second = Entry(); first.name = "first"; second.name = "second";
  auto selected = Select({first, second});
  ASSERT_TRUE(selected); ASSERT_EQ(2u, selected->size());
  std::vector<std::string> tokens;
  for (const auto& cap : *selected) tokens.push_back(cap->metadata().capability);
  FlushClient(); EXPECT_TRUE(destroyed_.empty()); EXPECT_TRUE(releases_.empty());
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://replacement.test/"));
  FlushClient(); ExpectReleased(tokens);
  for (const auto& cap : *selected) EXPECT_FALSE(cap->Admitted());
  EXPECT_EQ(1u, destroyed_["first"]); EXPECT_EQ(1u, destroyed_["second"]);
  selected.reset(); FlushClient(); ExpectReleased(tokens);
}

TEST_F(GuestJoinedFilesTest, ChildEntryAndOpenWriteKeepOnlyTheirNativeOwnership) {
  auto root = Root(); ASSERT_TRUE(root);
  const auto document = root->original()->GetWeakDocumentPtr();
  auto child = Entry(); child.name = "child"; child.ancestors = {root->metadata().identity};
  auto child_result = Reply(root, "child-entry", {child});
  ASSERT_TRUE(child_result);
  auto children = root->Children(child_result); ASSERT_TRUE(children); ASSERT_EQ(1u, children->size());
  const auto child_token = children->front()->metadata().capability;
  child_result.reset(); FlushClient(); EXPECT_TRUE(destroyed_.empty());
  auto transaction = Entry(); transaction.name = "transaction";
  auto write_result = Reply(children->front(), "open-write", {transaction});
  ASSERT_TRUE(write_result);
  auto writers = children->front()->Children(write_result); ASSERT_TRUE(writers); ASSERT_EQ(1u, writers->size());
  const auto writer_token = writers->front()->metadata().capability;
  write_result.reset(); FlushClient(); EXPECT_TRUE(destroyed_.empty()); EXPECT_TRUE(releases_.empty());
  writers.reset(); FlushClient(); ExpectReleased({writer_token});
  EXPECT_EQ(1u, destroyed_["transaction"]); EXPECT_EQ(0u, destroyed_["child"]);
  children.reset(); FlushClient(); ExpectReleased({child_token, writer_token});
  EXPECT_EQ(1u, destroyed_["child"]); EXPECT_EQ(0u, destroyed_["root"]);
  EXPECT_TRUE(document.AsRenderFrameHostIfValid()); EXPECT_TRUE(root->Admitted());
  EXPECT_EQ((std::vector<std::string>{"completed", "completed", "completed"}), app_endings_);
  ReleaseRoot(root);
}

TEST_F(GuestJoinedFilesTest, TheAppIsNeverAskedForWhatItsFileDoesNotAllow) {
  auto read_only = Entry(), write_only = Entry(), open = Entry();
  read_only.name = "read-only"; read_only.writable = false;
  write_only.name = "write-only"; write_only.readable = false;
  open.name = "open";
  auto selected = Select({read_only, write_only, open});
  ASSERT_TRUE(selected); ASSERT_EQ(3u, selected->size());
  const auto reader = (*selected)[0]->metadata().capability, writer = (*selected)[1]->metadata().capability,
             both = (*selected)[2]->metadata().capability;
  const auto with = [](const char* name, auto value) { base::DictValue details; details.Set(name, value); return details; };
  for (const char* operation : {"open-write", "write", "truncate", "close", "abort", "remove", "child-entry",
                                "rename", "move"}) {
    SCOPED_TRACE(operation);
    EXPECT_EQ("denied", Forge(reader, operation));
    EXPECT_EQ("asked", Forge(writer, operation));
  }
  for (const char* operation : {"read", "entries", "child-file", "child-directory"}) {
    SCOPED_TRACE(operation);
    EXPECT_EQ("denied", Forge(writer, operation));
    EXPECT_EQ("asked", Forge(reader, operation));
    EXPECT_EQ("denied", Forge(reader, operation, with("create", true)));
    EXPECT_EQ("asked", Forge(both, operation, with("create", true)));
  }
  EXPECT_EQ("denied", Forge(reader, "permission", with("write", true)));
  EXPECT_EQ("denied", Forge(writer, "permission", with("write", false)));
  EXPECT_EQ("asked", Forge(writer, "permission", with("write", true)));
  EXPECT_EQ("asked", Forge(reader, "stat"));
  for (const char* operation : {"rename", "move"}) {
    SCOPED_TRACE(operation);
    EXPECT_EQ("denied", Forge(both, operation, with("destination", reader)));
    EXPECT_EQ("asked", Forge(both, operation, with("destination", writer)));
  }
  EXPECT_EQ("asked", Forge(both, "resolve", with("destination", reader)));
  for (const char* operation : {"", "erase", "file-read"}) {
    SCOPED_TRACE(operation);
    EXPECT_EQ("denied", Forge(both, operation));
  }
}

TEST_F(GuestJoinedFilesTest, NothingAsksAFileOfAnotherViewWhetherItCanBeChanged) {
  auto mine = Entry(), other = Entry(); other.name = "other-view";
  auto selected = Select({mine});
  ASSERT_TRUE(selected);
  const auto file = selected->front()->metadata().capability;
  const auto [token, view] = SelectInAnotherView(other);
  const auto to = [&token] { base::DictValue details; details.Set("destination", token); return details; };
  for (const char* operation : {"rename", "move"}) {
    SCOPED_TRACE(operation);
    getters_ = 0;
    EXPECT_EQ("none", Forge(file, operation, to()));
    EXPECT_EQ(0, getters_);
  }
  // These look across views, as before, and ask it for nothing.
  for (const char* operation : {"compare", "resolve"}) {
    SCOPED_TRACE(operation);
    getters_ = 0;
    EXPECT_EQ("asked", Forge(file, operation, to()));
    EXPECT_EQ(0, getters_);
  }
  view->Retire();
  view->Wait();
  base::RunLoop().RunUntilIdle();
  EXPECT_EQ(1u, destroyed_["other-view"]);
}

TEST_F(GuestJoinedFilesTest, TheAppHearsNothingOfARefusedOperation) {
  auto read_only = Entry(); read_only.writable = false;
  auto selected = Select({read_only});
  ASSERT_TRUE(selected);
  FlushClient();
  const auto before = app_endings_;
  // As one that the user takes part in, whose answers normally give a receipt.
  base::DictValue details; details.Set("interaction", true);
  EXPECT_EQ("denied", Forge(selected->front()->metadata().capability, "remove", std::move(details)));
  sink_->Event(owner_, "fullscreen-changed", R"({"generation":"5","fullscreen":false})");
  ASSERT_TRUE(barrier_.WaitAndClear());
  EXPECT_EQ(before, app_endings_);
}

struct PickerRegistration {
  storage::FileSystemURL url;
  std::string mount;
};
std::optional<PickerRegistration> FindPickerRegistration(content::BrowserContext* browser,
    storage::FileSystemContext* context, const Metadata& entry) {
  std::vector<storage::MountPoints::MountPointInfo> mounts;
  storage::ExternalMountPoints::GetSystemInstance()->AddMountPointInfosTo(&mounts);
  for (const auto& mount : mounts) {
    const auto path = base::FilePath::FromUTF8Unsafe(mount.name).AppendASCII(entry.name);
    auto url = context->CreateCrackedFileSystemURL(blink::StorageKey(),
        storage::kFileSystemTypeExternal, path);
    if (!url.is_valid()) continue;
    auto cap = Cap::FromURL(browser, url);
    if (cap && cap->metadata().capability == entry.capability)
      return PickerRegistration{std::move(url), mount.name};
  }
  return std::nullopt;
}

TEST_F(GuestNativeFilesTest, OpenMultiplePickerRollsBackFileBeforeRejectedDirectory) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  auto first = Entry(), directory = Entry(); directory.directory = true; directory.size = 0;
  app->selected = {first, directory};
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  const auto document = frame->GetWeakDocumentPtr();
  auto* context = frame->GetStoragePartition()->GetFileSystemContext();
  content::FileSystemChooser::Options options(ui::SelectFileDialog::SELECT_OPEN_MULTI_FILE,
      blink::mojom::AcceptsTypesInfo::New(), u"", {}, {});
  auto canceller = content::WebContentsBasedCanceller::Create(frame,
      content::WebContentsBasedCanceller::CancelCondition::kActiveState);
  ASSERT_TRUE(canceller);
  std::optional<PickerRegistration> registration;
  base::test::TestFuture<blink::mojom::FileSystemAccessErrorPtr, std::vector<content::PathInfo>> result;
  content::ShowAlloyGuestFilePicker(frame, options, base::BindOnce(
      [](content::BrowserContext* browser, storage::FileSystemContext* context, Metadata first,
          std::optional<PickerRegistration>* registration, content::FileSystemChooser::ResultCallback reply,
          blink::mojom::FileSystemAccessErrorPtr error, std::vector<content::PathInfo> paths) {
        // Observe the actual first registration while Selected still owns its
        // local vector. Keep only its URL/name, never a capability reference.
        *registration = FindPickerRegistration(browser, context, first);
        std::move(reply).Run(std::move(error), std::move(paths));
      }, profile(), base::RetainedRef(context), first, &registration, result.GetCallback()), {}, std::move(canceller));
  ASSERT_TRUE(result.Wait());
  EXPECT_NE(result.Get<0>()->status, blink::mojom::FileSystemAccessStatus::kOk);
  EXPECT_TRUE(result.Get<1>().empty());
  ASSERT_TRUE(registration);  // Proves we traversed partial native registration.
  EXPECT_FALSE(Cap::FromURL(profile(), registration->url));
  base::FilePath mounted_path;
  EXPECT_FALSE(storage::ExternalMountPoints::GetSystemInstance()->GetRegisteredPath(
      registration->mount, &mounted_path));
  EXPECT_EQ(app->releases.size(), 2u);
  for (const auto& entry : app->selected)
    EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), entry.capability), 1);
  EXPECT_EQ(document.AsRenderFrameHostIfValid(), frame);
  EXPECT_TRUE(app->live);
}

TEST_F(GuestNativeFilesTest, OpenMultiplePickerTransfersPinsToSelectionCleanup) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  app->selected = {Entry(), Entry()};
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  const auto document = frame->GetWeakDocumentPtr();
  auto* context = frame->GetStoragePartition()->GetFileSystemContext();
  content::FileSystemChooser::Options options(ui::SelectFileDialog::SELECT_OPEN_MULTI_FILE,
      blink::mojom::AcceptsTypesInfo::New(), u"", {}, {});
  auto canceller = content::WebContentsBasedCanceller::Create(frame,
      content::WebContentsBasedCanceller::CancelCondition::kActiveState);
  ASSERT_TRUE(canceller);
  base::test::TestFuture<blink::mojom::FileSystemAccessErrorPtr, std::vector<content::PathInfo>> result;
  content::ShowAlloyGuestFilePicker(frame, options, result.GetCallback(), {}, std::move(canceller));
  ASSERT_TRUE(result.Wait());
  ASSERT_EQ(result.Get<0>()->status, blink::mojom::FileSystemAccessStatus::kOk);
  ASSERT_EQ(result.Get<1>().size(), 2u);
  auto cleanup = content::HoldAlloyGuestFileSelection(frame, context, result.Get<1>());
  std::vector<PickerRegistration> registrations;
  for (size_t i = 0; i < app->selected.size(); ++i) {
    auto registration = FindPickerRegistration(profile(), context, app->selected[i]);
    ASSERT_TRUE(registration);
    auto cap = Cap::FromURL(profile(), registration->url);
    ASSERT_TRUE(cap); EXPECT_TRUE(cap->Admitted());
    EXPECT_EQ(cap->virtual_path(), result.Get<1>()[i].path);
    registrations.push_back(std::move(*registration));
  }
  EXPECT_TRUE(app->releases.empty());
  cleanup.RunAndReset(); cleanup.RunAndReset();
  for (const auto& registration : registrations) {
    EXPECT_FALSE(Cap::FromURL(profile(), registration.url));
    base::FilePath mounted_path;
    EXPECT_FALSE(storage::ExternalMountPoints::GetSystemInstance()->GetRegisteredPath(
        registration.mount, &mounted_path));
  }
  EXPECT_EQ(app->releases.size(), 2u);
  for (const auto& entry : app->selected)
    EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), entry.capability), 1);
  EXPECT_EQ(document.AsRenderFrameHostIfValid(), frame);
  EXPECT_TRUE(app->live);
}

TEST_F(GuestNativeFilesTest, ReplyOwnershipClaimsOnceAndDrainsBeforeReentrantRetirement) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  const auto first = Entry(), second = Entry(), third = Entry();
  auto result = EntriesResult({first, second, third, second});
  auto owner = std::make_shared<content::AlloyGuestFileReplyOwnership>(web_contents()->GetWeakPtr(), result);
  base::ScopedClosureRunner ticket(owner->Take(first.capability));
  EXPECT_FALSE(owner->Take(first.capability));
  EXPECT_FALSE(owner->Take(Entry().capability));
  app->on_release = base::BindRepeating(&content::AlloyGuestFileReplyOwnership::Abort,
      base::Unretained(owner.get()));
  owner->Abort();
  EXPECT_EQ(app->releases.size(), 2u);
  EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), second.capability), 1);
  EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), third.capability), 1);
  EXPECT_FALSE(owner->Take(second.capability));
  ticket.RunAndReset(); ticket.RunAndReset();
  EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), first.capability), 1);
  app->on_release.Reset(); owner.reset();
  EXPECT_EQ(app->releases.size(), 3u);
}

TEST_F(GuestNativeFilesTest, RetainedFailedReplyRollsBackConstructedEntryAndUnvisitedTail) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto canonical = Entry(); canonical.ancestors = {Entry().identity};
  auto existing = Cap::Create(frame, canonical); ASSERT_TRUE(existing);
  auto conflict = canonical; conflict.capability = Entry().capability; conflict.ancestors.clear();
  const auto first = Entry(), tail = Entry();
  auto result = EntriesResult({first, conflict, tail});
  result->file_reply_ownership = std::make_shared<content::AlloyGuestFileReplyOwnership>(
      web_contents()->GetWeakPtr(), result);
  EXPECT_FALSE(Cap::DecodeEntries(frame, result));
  ASSERT_TRUE(result);  // Rejection must drain now, not on result destruction.
  EXPECT_TRUE(existing->Admitted());
  EXPECT_EQ(app->releases.size(), 3u);
  for (const auto& entry : {first, conflict, tail})
    EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), entry.capability), 1);
  EXPECT_FALSE(Cap::DecodeEntries(frame, result));
  result.reset(); EXPECT_EQ(app->releases.size(), 3u);
  existing.reset(); EXPECT_EQ(app->releases.size(), 4u);
}

TEST_F(GuestNativeFilesTest, ReplyOwnershipPrecedesMetadataValidationAndMissingFrame) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto invalid = Entry(); invalid.name = "../invalid";
  const auto tail = Entry();
  auto result = EntriesResult({invalid, tail});
  EXPECT_FALSE(Cap::DecodeEntries(frame, result));  // Direct-call local custody.
  EXPECT_EQ(app->releases.size(), 2u);
  const auto missing_frame = Entry();
  result = EntriesResult({missing_frame});
  result->file_reply_ownership = std::make_shared<content::AlloyGuestFileReplyOwnership>(
      web_contents()->GetWeakPtr(), result);
  EXPECT_FALSE(Cap::DecodeEntries(nullptr, result));
  EXPECT_EQ(app->releases.size(), 3u);
  EXPECT_EQ(app->releases.back(), missing_frame.capability);
  result.reset(); EXPECT_EQ(app->releases.size(), 3u);
}

TEST_F(GuestNativeFilesTest, DuplicateReplyTokenRollsBackWithoutDoubleRetirement) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto first = Entry(), tail = Entry();
  auto result = EntriesResult({first, first, tail});
  result->file_reply_ownership = std::make_shared<content::AlloyGuestFileReplyOwnership>(
      web_contents()->GetWeakPtr(), result);
  EXPECT_FALSE(Cap::DecodeEntries(web_contents()->GetPrimaryMainFrame(), result));
  EXPECT_EQ(app->releases.size(), 2u);
  EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), first.capability), 1);
  EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), tail.capability), 1);
  result.reset(); EXPECT_EQ(app->releases.size(), 2u);
}

TEST_F(GuestNativeFilesTest, EntriesWrappersOwnUndecodedRepliesAndRejectEndedOperations) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto cap = Cap::Create(frame, Entry()); ASSERT_TRUE(cap);
  app->defer_entries = true;
  for (const auto* operation : {"entries", "child-entry", "child-file", "child-directory", "open-write"}) {
    SCOPED_TRACE(operation);
    for (bool end_operation : {false, true}) {
      const auto first = Entry(), tail = Entry(); app->selected = {first, tail};
      bool admitted = true;
      base::test::TestFuture<Cap::Result> response;
      cap->Call(operation, {}, {}, response.GetCallback(),
          base::BindRepeating([](bool* admitted) { return *admitted; }, &admitted));
      ASSERT_TRUE(app->pending_entries);
      admitted = !end_operation;
      const auto before = app->releases.size();
      app->CompleteEntries();
      auto result = response.Take();
      EXPECT_EQ(result.has_value(), !end_operation);
      if (result) {
        EXPECT_TRUE(result->file_reply_ownership);
        EXPECT_EQ(app->releases.size(), before);
      }
      result.reset();  // No Children/DecodeEntries call.
      EXPECT_EQ(app->releases.size(), before + 2);
      EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), first.capability), 1);
      EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), tail.capability), 1);
      EXPECT_TRUE(cap->Admitted());
    }
  }
}

TEST_F(GuestNativeFilesTest, SelectWrapperOwnsWholeReplyAfterPresentationEnds) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  app->selected = {Entry(), Entry()}; app->defer_entries = true;
  bool admitted = true;
  base::test::TestFuture<std::optional<Cap::Entries>> response;
  Cap::Select(web_contents()->GetPrimaryMainFrame(), {}, response.GetCallback(),
      base::BindRepeating([](bool* admitted) { return *admitted; }, &admitted));
  ASSERT_TRUE(app->pending_entries);
  admitted = false; app->CompleteEntries();
  EXPECT_FALSE(response.Take());
  EXPECT_EQ(app->releases.size(), 2u);
  for (const auto& entry : app->selected)
    EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), entry.capability), 1);
}

TEST_F(GuestNativeFilesTest, SuccessfulReplyTransfersTicketsUntilNativeRetirement) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto parent = Cap::Create(frame, Entry()); ASSERT_TRUE(parent);
  for (const auto* operation : {"child-entry", "open-write"}) {
    SCOPED_TRACE(operation);
    app->selected = {Entry()};
    base::test::TestFuture<Cap::Result> response;
    parent->Call(operation, {}, {}, response.GetCallback());
    auto result = response.Take(); ASSERT_TRUE(result);
    auto entries = parent->Children(result); ASSERT_TRUE(entries); ASSERT_EQ(entries->size(), 1u);
    EXPECT_FALSE(parent->Children(result));  // Consumed tokens cannot be reacquired.
    result.reset();
    EXPECT_TRUE(entries->front()->Admitted());
    EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), app->selected.front().capability), 0);
    entries.reset();
    EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), app->selected.front().capability), 1);
  }
  app->selected = {Entry(), Entry()};
  base::test::TestFuture<std::optional<Cap::Entries>> response;
  Cap::Select(frame, {}, response.GetCallback());
  auto entries = response.Take(); ASSERT_TRUE(entries); ASSERT_EQ(entries->size(), 2u);
  for (const auto& cap : *entries) EXPECT_TRUE(cap->Admitted());
  app->Revoke();
  for (const auto& cap : *entries) EXPECT_FALSE(cap->Admitted());
  for (const auto& entry : app->selected)
    EXPECT_EQ(std::count(app->releases.begin(), app->releases.end(), entry.capability), 1);
  const auto retired = app->releases.size();
  entries.reset(); parent.reset();
  EXPECT_EQ(app->releases.size(), retired);
}

struct SnapshotAccessState {
  std::atomic<bool> allowed{false};
  std::atomic<int> reads{0};
  std::vector<GURL> destinations;
};
class SnapshotAccess final : public file_access::ScopedFileAccessDelegate {
 public:
  explicit SnapshotAccess(std::shared_ptr<SnapshotAccessState> state) : state_(std::move(state)) {}
  ~SnapshotAccess() override = default;
  void RequestFilesAccess(const std::vector<base::FilePath>&, const GURL&,
      base::OnceCallback<void(file_access::ScopedFileAccess)> callback) override {
    std::move(callback).Run(file_access::ScopedFileAccess::Denied());
  }
  void RequestFilesAccessForSystem(const std::vector<base::FilePath>&,
      base::OnceCallback<void(file_access::ScopedFileAccess)> callback) override {
    std::move(callback).Run(file_access::ScopedFileAccess::Denied());
  }
  void RequestDefaultFilesAccess(const std::vector<base::FilePath>&,
      base::OnceCallback<void(file_access::ScopedFileAccess)> callback) override {
    std::move(callback).Run(file_access::ScopedFileAccess::Denied());
  }
  RequestFilesAccessIOCallback CreateFileAccessCallback(const GURL& destination) const override {
    state_->destinations.push_back(destination);
    return base::BindRepeating([](std::shared_ptr<SnapshotAccessState> state,
        const std::vector<base::FilePath>&, base::OnceCallback<void(file_access::ScopedFileAccess)> callback) {
      ++state->reads;
      // Match the real DlpScopedFileAccessDelegate's queued IO reply. Inline
      // denial reenters the pinned BlobReader before Read installs its callback.
      content::GetIOThreadTaskRunner({})->PostTask(FROM_HERE, base::BindOnce(std::move(callback),
          state->allowed ? file_access::ScopedFileAccess::Allowed() : file_access::ScopedFileAccess::Denied()));
    }, state_);
  }
 private:
  std::shared_ptr<SnapshotAccessState> state_;
};
class SnapshotBlobRead final : public mojo::DataPipeDrainer::Client {
 public:
  std::string Read(blink::mojom::Blob& blob) {
    mojo::ScopedDataPipeProducerHandle producer; mojo::ScopedDataPipeConsumerHandle consumer;
    CHECK_EQ(mojo::CreateDataPipe(nullptr, producer, consumer), MOJO_RESULT_OK);
    blob.ReadAll(std::move(producer), mojo::NullRemote());
    mojo::DataPipeDrainer drain(this, std::move(consumer));
    EXPECT_TRUE(complete_.Wait()); return bytes_;
  }
  void OnDataAvailable(base::span<const uint8_t> bytes) override { bytes_.append(bytes.begin(), bytes.end()); }
  void OnDataComplete() override { complete_.SetValue(); }
 private:
  std::string bytes_;
  base::test::TestFuture<void> complete_;
};

TEST_F(GuestNativeFilesTest, NativeSnapshotBlobPreservesDestinationFileAccessChecks) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame(); auto cap = Cap::Create(frame, Entry());
  base::test::TestFuture<std::optional<content::AlloyGuestUploadFiles>> result;
  content::SnapshotAlloyGuestFiles(frame, {cap}, false, result.GetCallback());
  auto selected = result.Take(); ASSERT_TRUE(selected); const auto path = selected->files[0].path;
  ASSERT_FALSE(file_access::ScopedFileAccessDelegate::HasInstance());
  auto state = std::make_shared<SnapshotAccessState>(); SnapshotAccess access(state);
  auto snapshot = content::CreateAlloyGuestUploadBlob(frame, path); ASSERT_TRUE(snapshot);
  EXPECT_EQ(state->destinations, std::vector<GURL>{frame->GetLastCommittedURL()});
  mojo::Remote<blink::mojom::Blob> blob(std::move(snapshot->blob));
  EXPECT_TRUE(SnapshotBlobRead().Read(*blob).empty());
  EXPECT_GE(state->reads.load(), 1);
  state->allowed = true;
  EXPECT_EQ(SnapshotBlobRead().Read(*blob), "abcdef");
  EXPECT_GE(state->reads.load(), 2);
  selected.reset(); content::RunAllTasksUntilIdle(); EXPECT_TRUE(base::PathExists(path));
  blob.reset(); content::RunAllTasksUntilIdle(); EXPECT_FALSE(base::PathExists(path));
  app->Revoke();
}

TEST_F(GuestNativeFilesTest, RendererReturnRelayRetainsSnapshotThroughNativeCopiesAndConsumption) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame(); auto cap = Cap::Create(frame, Entry()); ASSERT_TRUE(cap);
  base::test::TestFuture<std::optional<content::AlloyGuestUploadFiles>> result;
  content::SnapshotAlloyGuestFiles(frame, {cap}, false, result.GetCallback());
  auto selected = result.Take(); ASSERT_TRUE(selected); const auto path = selected->files[0].path;
  auto incoming = blink::mojom::DragData::New();
  auto item = blink::mojom::DataTransferFile::New(); item->path = path;
  item->display_name = base::FilePath::FromUTF8Unsafe(cap->metadata().name);
  item->serialized_blob = content::CreateAlloyGuestUploadBlob(frame, path); ASSERT_TRUE(item->serialized_blob);
  incoming->items.push_back(blink::mojom::DragItem::NewFile(std::move(item)));
  auto native = content::DragDataToDropData(*incoming);
  EXPECT_TRUE(incoming->items[0]->get_file()->serialized_blob->blob.is_valid());
  auto relay = native; native.filenames.clear(); incoming.reset(); selected.reset();
  content::RunAllTasksUntilIdle();
  EXPECT_TRUE(relay.filenames[0].native_file_lifetime);
  EXPECT_TRUE(base::PathExists(path));
  if (!base::PathExists(path)) { app->Revoke(); return; }
  auto* manager = static_cast<content::FileSystemAccessManagerImpl*>(
      frame->GetStoragePartition()->GetFileSystemAccessEntryFactory());
  auto received = content::FileInfosToDataTransferFiles(relay.filenames, manager, frame->GetProcess()->GetID().GetUnsafeValue());
  ASSERT_EQ(received.size(), 1u); ASSERT_TRUE(received[0]->serialized_blob);
  mojo::Remote<blink::mojom::Blob> blob(std::move(received[0]->serialized_blob->blob));
  relay.filenames.clear(); content::RunAllTasksUntilIdle();
  EXPECT_EQ(SnapshotBlobRead().Read(*blob), "abcdef");
  blob.reset(); received.clear(); content::RunAllTasksUntilIdle();
  EXPECT_FALSE(base::PathExists(path));
  auto ordinary = blink::mojom::DragData::New(); auto plain = blink::mojom::DataTransferFile::New();
  plain->path = base::FilePath("/unopened-path-only-selection");
  ordinary->items.push_back(blink::mojom::DragItem::NewFile(std::move(plain)));
  auto fallback = content::DragDataToDropData(*ordinary);
  ASSERT_EQ(fallback.filenames.size(), 1u); EXPECT_FALSE(fallback.filenames[0].native_file_lifetime);
  EXPECT_EQ(fallback.filenames[0].path, base::FilePath("/unopened-path-only-selection"));
  app->Revoke();
}

class SelectedFiles final : public content::FileSelectListener {
 public:
  std::vector<blink::mojom::FileChooserFileInfoPtr> files;
  base::test::TestFuture<void> ready;
  void FileSelected(std::vector<blink::mojom::FileChooserFileInfoPtr> result,
      const base::FilePath&, blink::mojom::FileChooserParams::Mode) override {
    files = std::move(result); ready.SetValue();
  }
  void FileSelectionCanceled() override { ready.SetValue(); }
 private:
  ~SelectedFiles() override = default;
};

TEST_F(GuestNativeFilesTest, RoundTwoDiscardedNativeChooserDeliveryReleasesBacking) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get(); app->selected = {Entry()};
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto listener = base::MakeRefCounted<SelectedFiles>();
  blink::mojom::FileChooserParams params;
  content::SelectAlloyGuestUploadFiles(frame, params, listener);
  ASSERT_TRUE(listener->ready.Wait()); ASSERT_EQ(listener->files.size(), 1u);
  const auto path = listener->files[0]->get_native_file()->file_path;
  ASSERT_TRUE(base::PathExists(path));
  listener->files.clear(); content::RunAllTasksUntilIdle();
  EXPECT_FALSE(base::PathExists(path));
  EXPECT_FALSE(content::GetAlloyGuestUploadProof(frame, path));
  EXPECT_TRUE(app->live); app->Revoke();
}

TEST_F(GuestNativeFilesTest, RoundTwoPartiallyFilteredSelectionDoesNotPinTheLastBlob) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  auto other = Entry(); other.name = "other.txt"; app->selected = {Entry(), other};
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto listener = base::MakeRefCounted<SelectedFiles>();
  blink::mojom::FileChooserParams params; params.mode = blink::mojom::FileChooserParams::Mode::kOpenMultiple;
  content::SelectAlloyGuestUploadFiles(frame, params, listener);
  ASSERT_TRUE(listener->ready.Wait()); ASSERT_EQ(listener->files.size(), 2u);
  const auto accepted = listener->files[0]->get_native_file()->file_path;
  const auto discarded = listener->files[1]->get_native_file()->file_path;
  listener->files.erase(listener->files.begin() + 1);
  content::ChildProcessSecurityPolicyImpl::GetInstance()->GrantReadFile(frame->GetProcess()->GetID(), accepted);
  mojo::AssociatedRemote<blink::mojom::FileBackedBlobFactory> factory;
  content::FileBackedBlobFactoryFrameImpl::CreateForCurrentDocument(frame, factory.BindNewEndpointAndPassDedicatedReceiver());
  mojo::Remote<blink::mojom::Blob> blob; base::test::TestFuture<const std::string&> registered;
  factory->RegisterBlob(blob.BindNewPipeAndPassReceiver(), "text/plain",
      blink::mojom::DataElementFile::New(accepted, 0, 6, std::nullopt), /*block_on_registration=*/true,
      registered.GetCallback());
  ASSERT_TRUE(registered.Wait()); listener->files.clear(); content::RunAllTasksUntilIdle();
  std::string bytes; EXPECT_TRUE(base::ReadFileToString(accepted, &bytes)); EXPECT_EQ(bytes, "abcdef");
  blob.reset(); content::RunAllTasksUntilIdle();
  EXPECT_FALSE(base::PathExists(accepted)); EXPECT_FALSE(base::PathExists(discarded));
  EXPECT_TRUE(app->live); app->Revoke();
}

TEST_F(GuestNativeFilesTest, RoundTwoNativeFileCopyOutlivesSourceHandoffUntilConsumption) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame(); auto cap = Cap::Create(frame, Entry());
  base::test::TestFuture<std::optional<content::AlloyGuestUploadFiles>> result;
  content::SnapshotAlloyGuestFiles(frame, {cap}, false, result.GetCallback());
  auto source = result.Take(); ASSERT_TRUE(source); ASSERT_EQ(source->files.size(), 1u);
  auto delivered = source->files; const auto path = delivered[0].path;
  source.reset(); content::RunAllTasksUntilIdle();
  ASSERT_TRUE(content::GetAlloyGuestUploadProof(frame, path));
  auto consumer = content::AcquireAlloyGuestUploadConsumer(frame, path); ASSERT_TRUE(consumer);
  delivered.clear(); content::RunAllTasksUntilIdle();
  std::string bytes; EXPECT_TRUE(base::ReadFileToString(path, &bytes)); EXPECT_EQ(bytes, "abcdef");
  std::move(consumer).Run(); content::RunAllTasksUntilIdle();
  EXPECT_FALSE(base::PathExists(path)); EXPECT_TRUE(app->live); app->Revoke();
}

TEST_F(GuestNativeFilesTest, RoundTwoDisconnectedNativeChooserDropsDeliveredBacking) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get(); app->selected = {Entry()};
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto [chooser, remote] = content::FileChooserImpl::CreateForTesting(content::RenderFrameHostImpl::From(frame));
  auto native_listener = base::MakeRefCounted<content::FileChooserImpl::FileSelectListenerImpl>(chooser);
  native_listener->SetFullscreenBlock(base::ScopedClosureRunner(base::DoNothing()));
  auto selected = base::MakeRefCounted<SelectedFiles>(); blink::mojom::FileChooserParams params;
  content::SelectAlloyGuestUploadFiles(frame, params, selected);
  ASSERT_TRUE(selected->ready.Wait()); ASSERT_EQ(selected->files.size(), 1u);
  const auto path = selected->files[0]->get_native_file()->file_path;
  remote.reset(); content::RunAllTasksUntilIdle();
  native_listener->FileSelected(std::move(selected->files), {}, params.mode);
  content::RunAllTasksUntilIdle();
  EXPECT_FALSE(base::PathExists(path)); EXPECT_FALSE(content::GetAlloyGuestUploadProof(frame, path));
  EXPECT_TRUE(app->live); app->Revoke();
}

TEST_F(GuestNativeFilesTest, ScopedLookupAndReadsRetireWithoutFilesystemFallback) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>();
  auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto entry = Entry(); const auto token = entry.capability;
  auto cap = Cap::Create(web_contents()->GetPrimaryMainFrame(), std::move(entry));
  ASSERT_TRUE(cap); ASSERT_TRUE(cap->Admitted());
  auto* context = web_contents()->GetPrimaryMainFrame()->GetStoragePartition()->GetFileSystemContext();
  ASSERT_TRUE(cap->RegisterURL(profile(), context));
  auto url = context->CreateCrackedFileSystemURL(blink::StorageKey(),
      storage::kFileSystemTypeExternal, cap->virtual_path());
  ASSERT_TRUE(url.is_valid());
  EXPECT_EQ(Cap::FromURL(profile(), url).get(), cap.get());
  base::test::TestFuture<Cap::Result> result;
  cap->Read(1, 3, 1234, result.GetCallback());
  ASSERT_TRUE(result.Get()); ASSERT_EQ(result.Get()->bytes.size(), 1u);
  EXPECT_EQ(result.Get()->bytes[0], "bcd"); EXPECT_EQ(app->reads, 1);
  app->Revoke();
  EXPECT_FALSE(cap->Admitted()); EXPECT_FALSE(Cap::FromURL(profile(), url));
  base::test::TestFuture<Cap::Result> late;
  cap->Read(0, 1, 1234, late.GetCallback());
  EXPECT_FALSE(late.Get()); EXPECT_EQ(app->reads, 1);
  ASSERT_EQ(app->releases.size(), 1u); EXPECT_EQ(app->releases[0], token);
  cap->Retire(); EXPECT_EQ(app->releases.size(), 1u);
}

TEST_F(GuestNativeFilesTest, PathOnlyUploadsAreSealedRamAndOriginalDocumentOwned) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto cap = Cap::Create(frame, Entry()); ASSERT_TRUE(cap);
  base::test::TestFuture<std::optional<content::AlloyGuestUploadFiles>> result;
  content::SnapshotAlloyGuestFiles(frame, {cap}, false, result.GetCallback());
  ASSERT_TRUE(result.Get()); ASSERT_EQ(result.Get()->files.size(), 1u);
  const auto path = result.Get()->files[0].path;
  auto proof = content::GetAlloyGuestUploadProof(frame, path); ASSERT_TRUE(proof);
  ASSERT_TRUE(proof->admitted.Run());
  EXPECT_FALSE(content::GetAlloyGuestUploadProof(frame, base::FilePath("/unselected")));
  auto verify = [&proof] {
    base::test::TestFuture<bool> checked;
    base::ThreadPool::PostTaskAndReplyWithResult(FROM_HERE, {base::MayBlock()},
        base::BindOnce([](base::RepeatingCallback<bool()> verify) { return verify.Run(); }, proof->verify), checked.GetCallback());
    return checked.Get();
  };
  EXPECT_TRUE(verify());
  std::string bytes; ASSERT_TRUE(base::ReadFileToString(path, &bytes)); EXPECT_EQ(bytes, "abcdef");
  {
    base::ScopedFD fd(open(path.value().c_str(), O_RDWR | O_CLOEXEC)); ASSERT_TRUE(fd.is_valid());
    struct statfs fs; ASSERT_EQ(fstatfs(fd.get(), &fs), 0); EXPECT_EQ(fs.f_type, TMPFS_MAGIC);
    EXPECT_EQ(fcntl(fd.get(), F_GET_SEALS), F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL);
    EXPECT_EQ(pwrite(fd.get(), "X", 1, 0), -1); EXPECT_EQ(errno, EPERM);
    EXPECT_EQ(ftruncate(fd.get(), 0), -1); EXPECT_EQ(errno, EPERM);
  }
  base::FilePath target; ASSERT_TRUE(base::ReadSymbolicLink(path, &target));
  base::ScopedTempDir other; ASSERT_TRUE(other.CreateUniqueTempDir());
  const auto unrelated = other.GetPath().AppendASCII("unselected.txt");
  ASSERT_TRUE(base::WriteFile(unrelated, "unselected"));
  ASSERT_TRUE(base::DeleteFile(path)); ASSERT_TRUE(base::CreateSymbolicLink(unrelated, path));
  EXPECT_FALSE(verify());  // A known alias string never grants a different inode.
  ASSERT_TRUE(base::DeleteFile(path)); ASSERT_TRUE(base::CreateSymbolicLink(target, path));
  EXPECT_TRUE(verify());
  app->Revoke(); task_environment()->RunUntilIdle();
  EXPECT_FALSE(proof->admitted.Run()); EXPECT_FALSE(verify());
  EXPECT_FALSE(base::PathExists(path));
}

TEST_F(GuestNativeFilesTest, ReviewUploadBackingEndsAtLastNativeBlobConsumerNotDocumentEnd) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto cap = Cap::Create(frame, Entry()); ASSERT_TRUE(cap);
  base::test::TestFuture<std::optional<content::AlloyGuestUploadFiles>> result;
  content::SnapshotAlloyGuestFiles(frame, {cap}, false, result.GetCallback());
  ASSERT_TRUE(result.Get()); const auto path = result.Get()->files[0].path;
  auto selection = result.Take();
  auto* manager = static_cast<content::FileSystemAccessManagerImpl*>(
      frame->GetStoragePartition()->GetFileSystemAccessEntryFactory());
  const auto url = manager->context()->CreateCrackedFileSystemURL(
      blink::StorageKey(), storage::kFileSystemTypeLocal, path);
  mojo::Remote<blink::mojom::FileSystemAccessDataTransferToken> token, token_clone;
  manager->CreateFileSystemAccessDataTransferToken(content::PathInfo(path),
      frame->GetProcess()->GetID().GetUnsafeValue(), token.BindNewPipeAndPassReceiver());
  token->Clone(token_clone.BindNewPipeAndPassReceiver()); token.FlushForTesting();
  token.reset(); cap.reset();
  content::ChildProcessSecurityPolicyImpl::GetInstance()->GrantReadFile(frame->GetProcess()->GetID(), path);
  mojo::AssociatedRemote<blink::mojom::FileBackedBlobFactory> factory;
  content::FileBackedBlobFactoryFrameImpl::CreateForCurrentDocument(frame, factory.BindNewEndpointAndPassDedicatedReceiver());
  mojo::Remote<blink::mojom::Blob> blob, clone;
  base::test::TestFuture<const std::string&> registered;
  factory->RegisterBlob(blob.BindNewPipeAndPassReceiver(), "text/plain",
      blink::mojom::DataElementFile::New(path, 0, 6, std::nullopt), /*block_on_registration=*/true,
      registered.GetCallback());
  ASSERT_TRUE(registered.Wait());
  // Release the source handoff only after the real native Blob acquired it.
  selection.reset();
  blob->Clone(clone.BindNewPipeAndPassReceiver()); blob.FlushForTesting();
  blob.reset(); content::RunAllTasksUntilIdle();
  EXPECT_TRUE(base::PathExists(path)); EXPECT_TRUE(app->live);
  clone.reset(); content::RunAllTasksUntilIdle(); task_environment()->RunUntilIdle();
  EXPECT_FALSE(base::PathExists(path));
  EXPECT_FALSE(content::GetAlloyGuestUploadProof(frame, path));
  {
    auto retained = Cap::FromURL(profile(), url);
    EXPECT_TRUE(retained);
    if (retained) EXPECT_TRUE(retained->Admitted());
  }
  token_clone.reset(); content::RunAllTasksUntilIdle();
  EXPECT_FALSE(Cap::FromURL(profile(), url));
  EXPECT_TRUE(app->live);
  app->Revoke(); task_environment()->RunUntilIdle();
}

TEST_F(GuestNativeFilesTest, ReviewSequenceOwnedFactoriesAdoptTheirInitialReference) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  auto provider = std::make_unique<FileProvider>(); auto* app = provider.get();
  content::AlloyGuestIntegration::Install(web_contents(), std::move(provider));
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto cap = Cap::Create(frame, Entry()); ASSERT_TRUE(cap);
  EXPECT_TRUE(cap->HasOneRef());
  auto binding = content::AlloyGuestFileBinding::Create(frame, cap); ASSERT_TRUE(binding);
  EXPECT_TRUE(binding->HasOneRef());
  EXPECT_FALSE(cap->HasOneRef());
  binding.reset(); content::RunAllTasksUntilIdle();
  EXPECT_TRUE(cap->HasOneRef());
  app->Revoke();
}

TEST(GuestFileMetadata, RejectsPathAuthorityAndNativeExtentOverflow) {
  base::DictValue value;
  const auto entry = Entry();
  value.Set("capability", entry.capability); value.Set("identity", entry.identity);
  value.Set("name", entry.name); value.Set("mime", entry.mime);
  value.Set("ancestors", base::ListValue());
  value.Set("size", "6"); value.Set("modified-ms", "1234");
  value.Set("directory", false); value.Set("readable", true); value.Set("writable", true);
  EXPECT_TRUE(Metadata::Parse(value));
  value.Set("name", "../outside"); EXPECT_FALSE(Metadata::Parse(value));
  value.Set("name", entry.name); value.Set("size", "18446744073709551615");
  EXPECT_FALSE(Metadata::Parse(value));
  value.Set("size", "6"); value.Set("capability", "/host/path");
  EXPECT_FALSE(Metadata::Parse(value));
}

TEST_F(GuestNativeFilesTest, OpaqueLineageKeepsRepeatedSelectionsAndParentLocksConsistent) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  content::AlloyGuestIntegration::Install(web_contents(), std::make_unique<FileProvider>());
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto parent = Entry(); parent.directory = true; parent.size = 0; parent.name = "folder";
  auto child = Entry(); child.ancestors = {parent.identity};
  auto cap = Cap::Create(frame, child); ASSERT_TRUE(cap);
  auto root = Cap::Create(frame, parent); ASSERT_TRUE(root);
  auto* context = frame->GetStoragePartition()->GetFileSystemContext();
  EXPECT_TRUE(root->IdentityURL(context).path().IsParent(cap->IdentityURL(context).path()));
  child.capability = base::UnguessableToken::Create().ToString();
  auto repeated = Cap::Create(frame, child); ASSERT_TRUE(repeated);
  EXPECT_EQ(repeated->IdentityURL(context), cap->IdentityURL(context));
  EXPECT_EQ(repeated->UniqueId(), cap->UniqueId());
  ASSERT_EQ(cap->UniqueId().size(), 36u); EXPECT_EQ(cap->UniqueId()[14], '4');
  child.ancestors.clear();
  EXPECT_FALSE(Cap::Create(frame, child));
  parent.directory = false;
  EXPECT_FALSE(Cap::Create(frame, parent));
}

TEST_F(GuestNativeFilesTest, RemintingCannotTurnAnEndedIssuingBindingIntoANewGrant) {
  content::WebContentsTester::For(web_contents())->NavigateAndCommit(GURL("https://files.test/"));
  content::AlloyGuestIntegration::Install(web_contents(), std::make_unique<FileProvider>());
  auto* frame = web_contents()->GetPrimaryMainFrame();
  auto cap = Cap::Create(frame, Entry()); ASSERT_TRUE(cap);
  auto* context = frame->GetStoragePartition()->GetFileSystemContext();
  ASSERT_TRUE(cap->RegisterURL(profile(), context));
  const auto url = context->CreateCrackedFileSystemURL(frame->GetStorageKey(),
      storage::kFileSystemTypeExternal, cap->virtual_path());
  auto issuer = content::AlloyGuestFileBinding::Create(frame, cap); ASSERT_TRUE(issuer);
  issuer->Retire(); ASSERT_TRUE(cap->Admitted()); ASSERT_FALSE(issuer->Admitted());
  auto grant = base::MakeRefCounted<content::FixedFileSystemAccessPermissionGrant>(
      blink::mojom::PermissionStatus::GRANTED, content::PathInfo(url.path()));
  using Manager = content::FileSystemAccessManagerImpl;
  Manager::SharedHandleState state(grant, grant); state.guest_file = cap; state.guest_binding = issuer;
  auto* manager = static_cast<Manager*>(frame->GetStoragePartition()->GetFileSystemAccessEntryFactory());
  Manager::BindingContext binding(frame->GetStorageKey(), frame->GetLastCommittedURL(), frame->GetGlobalId());
  auto handle = content::CreateAlloyGuestFileHandle(manager, binding, url, cap->metadata().name, state);
  base::test::TestFuture<blink::mojom::PermissionStatus> permission;
  handle->GetPermissionStatus(blink::mojom::FileSystemAccessPermissionMode::kRead, permission.GetCallback());
  EXPECT_EQ(permission.Get(), blink::mojom::PermissionStatus::DENIED);
}
TEST(GuestDragSequence, DropWaitsForTheLatestNativeReplyEvenWhenRepliesReorder) {
  AlloyGuestDragSequence sequence;
  auto enter = sequence.Reply(); auto over = sequence.Reply();
  bool dropped = false;
  EXPECT_TRUE(sequence.DeferDropIfPending(base::BindOnce([](bool* flag) { *flag = true; }, &dropped)));
  std::move(over).Run(true); EXPECT_FALSE(dropped);
  std::move(enter).Run(false); EXPECT_TRUE(dropped);
  ASSERT_TRUE(sequence.Handling()); EXPECT_TRUE(*sequence.Handling());
}

TEST(GuestDragSequence, RetirementCancelsDropAndOldRepliesCannotReviveIt) {
  AlloyGuestDragSequence sequence;
  auto old = sequence.Reply(); bool old_drop = false, new_drop = false;
  EXPECT_TRUE(sequence.DeferDropIfPending(base::BindOnce([](bool* flag) { *flag = true; }, &old_drop)));
  sequence.Reset();
  auto fresh = sequence.Reply();
  EXPECT_TRUE(sequence.DeferDropIfPending(base::BindOnce([](bool* flag) { *flag = true; }, &new_drop)));
  std::move(old).Run(true); EXPECT_FALSE(old_drop); EXPECT_FALSE(new_drop);
  std::move(fresh).Run(false); EXPECT_FALSE(old_drop); EXPECT_TRUE(new_drop);
  ASSERT_TRUE(sequence.Handling()); EXPECT_FALSE(*sequence.Handling());
}

TEST(GuestDragSequence, LostRendererReplyCancelsRatherThanInventingADropDecision) {
  AlloyGuestDragSequence sequence;
  auto reply = sequence.Reply(); bool dropped = false;
  EXPECT_TRUE(sequence.DeferDropIfPending(base::BindOnce([](bool* flag) { *flag = true; }, &dropped)));
  reply.Reset(); EXPECT_FALSE(dropped); EXPECT_FALSE(sequence.Handling());
}

TEST(GuestDragSequence, AlreadyAcknowledgedTargetNeedsNoDeferral) {
  AlloyGuestDragSequence sequence;
  auto reply = sequence.Reply(); std::move(reply).Run(true);
  EXPECT_FALSE(sequence.DeferDropIfPending(base::DoNothing()));
  ASSERT_TRUE(sequence.Handling()); EXPECT_TRUE(*sequence.Handling());
}
}  // namespace
}  // namespace alloy::guest::integration
