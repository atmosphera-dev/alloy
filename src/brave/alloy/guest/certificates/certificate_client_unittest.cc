// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/certificate_client.h"

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "brave/alloy/guest/certificates/question_lane.h"
#include "cef/include/cef_api_hash.h"
#include "net/base/net_errors.h"
#include "testing/gmock/include/gmock/gmock.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::certificates {
namespace {
using testing::ElementsAre;
using testing::IsEmpty;
using testing::SizeIs;
using Request = AlloyGuestCertificateRequest;

class App final : public AlloyGuestCertificateHandler {
 public:
  void OnCertificateRequest(CefRefPtr<AlloyGuestSession>,
                            CefRefPtr<Request> request) override {
    asked.push_back(request->GetId());
    if (on_request) {
      on_request(request);
    }
    if (keep) {
      requests.push_back(request);
    }
  }
  void OnCertificateRequestWithdrawn(CefRefPtr<AlloyGuestSession>,
                                     uint64_t request_id) override {
    withdrawn.push_back(request_id);
  }
  bool keep = true;
  std::function<void(CefRefPtr<Request>)> on_request;
  std::vector<uint64_t> asked;
  std::vector<uint64_t> withdrawn;
  std::vector<CefRefPtr<Request>> requests;

 private:
  IMPLEMENT_REFCOUNTING(App);
};

Asker Page(uint64_t view = 1) {
  return {.view = view,
          .document = view * 10,
          .page = view * 100,
          .scheme = "https",
          .top_level_origin = "https://page.test"};
}

Error Untrusted(const std::string& host = "nas.home") {
  Error error;
  error.key.host = host;
  error.key.port = 8443;
  error.key.address = net::IPAddress(192, 168, 1, 5);
  error.net_error = net::ERR_CERT_AUTHORITY_INVALID;
  error.status =
      net::CERT_STATUS_AUTHORITY_INVALID | net::CERT_STATUS_DATE_INVALID;
  error.complete = true;
  error.certificates = {"leaf", std::string("a\0b", 3)};
  return error;
}

// The app's side against the guest's real lane and decisions. Calls and events
// wait in their queues until a test delivers them.
class CertificateClientTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_NE(cef_api_hash(CEF_API_VERSION, 0), nullptr);
    client_ = std::make_shared<CertificateClient>(
        [this](std::string operation, std::string payload) {
          if (session_active_) {
            calls_.emplace_back(std::move(operation), std::move(payload));
          }
          return session_active_;
        });
  }
  void TearDown() override {
    app_->requests.clear();
    app_->on_request = nullptr;
  }

  void DeliverCalls() {
    while (!calls_.empty()) {
      auto [operation, payload] = std::move(calls_.front());
      calls_.pop_front();
      EXPECT_TRUE(lane_.Call(operation, payload));
    }
  }
  void DeliverEvents() {
    while (!events_.empty()) {
      auto [operation, payload] = std::move(events_.front());
      events_.pop_front();
      EXPECT_TRUE(client_->Event(nullptr, operation, payload));
    }
  }
  void SetApp() {
    ASSERT_TRUE(client_->SetHandler(app_));
    DeliverCalls();
  }
  // Returns the index of the request in |answers_|.
  size_t Ask(const Asker& asker, const Error& error) {
    answers_.emplace_back();
    decisions_.Ask(asker, error,
                   base::BindOnce(
                       [](std::deque<std::optional<bool>>* answers,
                          size_t index, bool accepted) {
                         (*answers)[index] = accepted;
                       },
                       &answers_, answers_.size() - 1));
    DeliverEvents();
    return answers_.size() - 1;
  }

  using Queue = std::deque<std::pair<std::string, std::string>>;
  bool session_active_ = true;
  Queue calls_;
  Queue events_;
  std::deque<std::optional<bool>> answers_;
  CertificateDecisions decisions_{CertificateDecisions::Lifetime::kSession};
  QuestionLane lane_{decisions_,
                     base::BindRepeating(
                         [](Queue* events, std::string operation,
                            std::string payload) {
                           events->emplace_back(std::move(operation),
                                                std::move(payload));
                         },
                         &events_)};
  CefRefPtr<App> app_ = new App;
  std::shared_ptr<CertificateClient> client_;
};

TEST_F(CertificateClientTest, RequestShowsWhatTheGuestReported) {
  SetApp();
  Ask(Page(), Untrusted("[::1]"));
  ASSERT_THAT(app_->requests, SizeIs(1));
  auto request = app_->requests[0];
  EXPECT_EQ(1u, request->GetViewId());
  EXPECT_EQ(100u, request->GetDocumentId());
  EXPECT_FALSE(request->IsMainFrame());
  EXPECT_EQ("https://page.test", request->GetTopLevelOrigin().ToString());
  EXPECT_EQ("https", request->GetScheme().ToString());
  EXPECT_EQ("[::1]", request->GetHost().ToString());
  EXPECT_EQ(8443, request->GetPort());
  EXPECT_EQ("192.168.1.5", request->GetAddress().ToString());
  EXPECT_EQ(net::ERR_CERT_AUTHORITY_INVALID, request->GetError());
  EXPECT_EQ(uint32_t{CERT_STATUS_AUTHORITY_INVALID | CERT_STATUS_DATE_INVALID},
            request->GetCertStatus());
  EXPECT_TRUE(request->CanAccept());
  ASSERT_EQ(2u, request->GetCertificateCount());
  auto issuer = request->GetCertificate(1);
  ASSERT_TRUE(issuer);
  std::string bytes(issuer->GetSize(), '-');
  EXPECT_EQ(bytes.size(), issuer->GetData(bytes.data(), bytes.size(), 0));
  EXPECT_EQ(std::string("a\0b", 3), bytes);
  EXPECT_FALSE(request->GetCertificate(2));
  // printf leaf | sha256sum
  EXPECT_EQ("9f91161f43433e49a6de6db680d79f60159f2e4ac9172621a12846428158440b", request->GetFingerprint().ToString());
}

TEST_F(CertificateClientTest, AnswerIsSingleUse) {
  SetApp();
  const auto accepted = Ask(Page(), Untrusted());
  EXPECT_TRUE(app_->requests[0]->Accept());
  EXPECT_FALSE(app_->requests[0]->Accept());
  app_->requests[0]->Refuse(true);
  EXPECT_THAT(calls_, SizeIs(1));
  DeliverCalls();
  EXPECT_EQ(true, answers_[accepted]);

  const auto refused = Ask(Page(), Untrusted("other.home"));
  app_->requests[1]->Refuse(false);
  EXPECT_FALSE(app_->requests[1]->Accept());
  DeliverCalls();
  EXPECT_EQ(false, answers_[refused]);
}

TEST_F(CertificateClientTest, RefusingTheRestOfTheDocumentReachesTheGuest) {
  SetApp();
  Ask(Page(), Untrusted());
  app_->requests[0]->Refuse(true);
  DeliverCalls();
  EXPECT_EQ(false, answers_[Ask(Page(), Untrusted("other.home"))]);
  EXPECT_THAT(app_->asked, SizeIs(1));
}

TEST_F(CertificateClientTest, AnswerInsideTheCallback) {
  SetApp();
  app_->on_request = [](CefRefPtr<Request> request) {
    EXPECT_TRUE(request->Accept());
  };
  const auto index = Ask(Page(), Untrusted());
  DeliverCalls();
  EXPECT_EQ(true, answers_[index]);
}

TEST_F(CertificateClientTest, DroppedRequestIsRefused) {
  SetApp();
  app_->keep = false;
  const auto ignored = Ask(Page(), Untrusted());
  DeliverCalls();
  EXPECT_EQ(false, answers_[ignored]);

  app_->keep = true;
  const auto dropped = Ask(Page(2), Untrusted("other.home"));
  EXPECT_THAT(calls_, IsEmpty());
  app_->requests.clear();
  DeliverCalls();
  EXPECT_EQ(false, answers_[dropped]);
  // An answered one sends nothing when it goes.
  Ask(Page(3), Untrusted("third.home"));
  EXPECT_TRUE(app_->requests[0]->Accept());
  DeliverCalls();
  app_->requests.clear();
  EXPECT_THAT(calls_, IsEmpty());
}

TEST_F(CertificateClientTest, ReportedErrorTakesNoAnswer) {
  SetApp();
  auto fatal = Untrusted();
  fatal.fatal = true;
  EXPECT_EQ(false, answers_[Ask(Page(), fatal)]);
  ASSERT_THAT(app_->requests, SizeIs(1));
  EXPECT_FALSE(app_->requests[0]->CanAccept());
  EXPECT_FALSE(app_->requests[0]->Accept());
  app_->requests[0]->Refuse(true);
  app_->requests.clear();
  EXPECT_THAT(calls_, IsEmpty());
}

TEST_F(CertificateClientTest, WithdrawnRequestIsClosedOnce) {
  SetApp();
  Ask(Page(), Untrusted());
  decisions_.StopView(1);
  DeliverEvents();
  EXPECT_THAT(app_->withdrawn, ElementsAre(app_->asked[0]));
  EXPECT_FALSE(app_->requests[0]->Accept());
  app_->requests.clear();
  EXPECT_THAT(calls_, IsEmpty());
}

// The answer and the withdrawal pass each other on the way.
TEST_F(CertificateClientTest, LateAnswerChangesNothingInTheGuest) {
  SetApp();
  const auto index = Ask(Page(), Untrusted());
  EXPECT_TRUE(app_->requests[0]->Accept());
  decisions_.StopView(1);
  DeliverCalls();
  DeliverEvents();
  EXPECT_EQ(false, answers_[index]);
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted()));
  EXPECT_THAT(app_->withdrawn, IsEmpty());
}

TEST_F(CertificateClientTest, NextHandlerGetsNothingOfThePrevious) {
  SetApp();
  Ask(Page(), Untrusted());
  // Asked before the guest knows of the change.
  answers_.emplace_back();
  decisions_.Ask(Page(2), Untrusted("other.home"),
                 base::BindOnce([](std::optional<bool>* answer,
                                   bool accepted) { *answer = accepted; },
                                &answers_.back()));
  CefRefPtr<App> next = new App;
  ASSERT_TRUE(client_->SetHandler(next));
  EXPECT_FALSE(app_->requests[0]->Accept());
  DeliverEvents();
  EXPECT_THAT(next->asked, IsEmpty());
  DeliverCalls();
  DeliverEvents();
  EXPECT_EQ(false, answers_[0]);
  EXPECT_EQ(false, answers_[1]);
  EXPECT_THAT(app_->asked, SizeIs(1));
  EXPECT_THAT(app_->withdrawn, IsEmpty());

  Ask(Page(3), Untrusted());
  EXPECT_THAT(next->asked, SizeIs(1));
  next->requests.clear();
}

TEST_F(CertificateClientTest, NoHandlerRefusesAndKeepsAccepted) {
  SetApp();
  Ask(Page(), Untrusted());
  EXPECT_TRUE(app_->requests[0]->Accept());
  DeliverCalls();
  const auto open = Ask(Page(), Untrusted("other.home"));
  ASSERT_TRUE(client_->SetHandler(nullptr));
  DeliverCalls();
  DeliverEvents();
  EXPECT_EQ(false, answers_[open]);
  EXPECT_EQ(false, answers_[Ask(Page(2), Untrusted("other.home"))]);
  EXPECT_EQ(true, answers_[Ask(Page(2), Untrusted())]);
  EXPECT_THAT(app_->asked, SizeIs(2));
}

TEST_F(CertificateClientTest, SessionEndClosesEveryPromptOnce) {
  SetApp();
  Ask(Page(1), Untrusted("a.home"));
  Ask(Page(2), Untrusted("b.home"));
  Ask(Page(3), Untrusted("c.home"));
  EXPECT_TRUE(app_->requests[1]->Accept());
  session_active_ = false;
  client_->Close(nullptr);
  client_->Close(nullptr);
  EXPECT_THAT(app_->withdrawn, ElementsAre(app_->asked[0], app_->asked[2]));
  EXPECT_FALSE(app_->requests[0]->Accept());
  EXPECT_FALSE(client_->SetHandler(app_));
  // What the guest still sends while it closes reaches nobody.
  decisions_.Close();
  DeliverEvents();
  EXPECT_THAT(app_->withdrawn, SizeIs(2));
}

TEST_F(CertificateClientTest, HandlerNeedsAnActiveSession) {
  session_active_ = false;
  EXPECT_FALSE(client_->SetHandler(app_));
  session_active_ = true;
  EXPECT_TRUE(client_->SetHandler(app_));
}

TEST_F(CertificateClientTest, RequestOutlivesItsSession) {
  SetApp();
  Ask(Page(), Untrusted());
  client_.reset();
  EXPECT_EQ("nas.home", app_->requests[0]->GetHost().ToString());
  EXPECT_FALSE(app_->requests[0]->Accept());
}

TEST_F(CertificateClientTest, BrokenEventsAreReported) {
  SetApp();
  Ask(Page(), Untrusted());
  const auto id = app_->asked[0];
  const auto repeated = PackQuestion({.handler = 1,
                                      .id = id,
                                      .view = 1,
                                      .error = -202});
  EXPECT_FALSE(client_->Event(nullptr, kQuestionEvent, *repeated));
  EXPECT_FALSE(client_->Event(nullptr, kQuestionEvent, "x"));
  EXPECT_FALSE(client_->Event(nullptr, kWithdrawnEvent, "x"));
  EXPECT_FALSE(
      client_->Event(nullptr, kWithdrawnEvent, PackWithdrawn({1, id + 1})));
  EXPECT_FALSE(client_->Event(nullptr, "accepted", ""));
  EXPECT_THAT(app_->asked, SizeIs(1));
  EXPECT_THAT(app_->withdrawn, IsEmpty());
}
}  // namespace
}  // namespace alloy::guest::certificates
