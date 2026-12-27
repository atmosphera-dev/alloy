// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/certificate_decisions.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/functional/bind.h"
#include "net/base/net_errors.h"
#include "net/cert/x509_certificate.h"
#include "net/cert/x509_util.h"
#include "net/ssl/ssl_info.h"
#include "net/test/cert_test_util.h"
#include "net/test/test_data_directory.h"
#include "testing/gmock/include/gmock/gmock.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace alloy::guest::certificates {
namespace {
using testing::ElementsAre;
using testing::IsEmpty;
using testing::SizeIs;
using Lifetime = CertificateDecisions::Lifetime;

constexpr Asker kPage{.view = 1, .document = 10, .main_frame = true};
constexpr Asker kResource{.view = 1, .document = 10};
constexpr Asker kReload{.view = 1, .document = 11, .main_frame = true};
constexpr Asker kOtherView{.view = 2, .document = 20, .main_frame = true};

Error Untrusted(const std::string& host = "nas.home") {
  Error error;
  error.key.host = host;
  error.key.port = 443;
  error.key.leaf.fill(1);
  error.key.address = net::IPAddress(192, 168, 1, 5);
  error.net_error = net::ERR_CERT_AUTHORITY_INVALID;
  error.status = net::CERT_STATUS_AUTHORITY_INVALID;
  error.complete = true;
  return error;
}

Error AlsoExpired() {
  auto error = Untrusted();
  error.net_error = net::ERR_CERT_DATE_INVALID;
  error.status |= net::CERT_STATUS_DATE_INVALID;
  return error;
}

class App final : public CertificateDecisions::Handler {
 public:
  void OnQuestion(const CertificateDecisions::Question& question) override {
    questions.push_back(question);
    if (answer) {
      answer(question.id);
    }
  }
  void OnWithdrawn(uint64_t id) override { withdrawn.push_back(id); }
  std::vector<std::string> Hosts() const {
    std::vector<std::string> hosts;
    for (const auto& question : questions) {
      hosts.push_back(question.error.key.host);
    }
    return hosts;
  }
  std::vector<CertificateDecisions::Question> questions;
  std::vector<uint64_t> withdrawn;
  std::function<void(uint64_t)> answer;
};

// What became of one request. A second answer would fail the OnceCallback.
class Request {
 public:
  Request(CertificateDecisions& decisions, const Asker& asker, const Error& error) {
    decisions.Ask(asker, error,
                  base::BindOnce([](std::shared_ptr<std::optional<bool>> out,
                                    bool accepted) {
                    ASSERT_FALSE(out->has_value());
                    *out = accepted;
                  }, answer_));
  }
  bool waiting() const { return !answer_->has_value(); }
  bool accepted() const { return *answer_ == true; }
  bool refused() const { return *answer_ == false; }

 private:
  // Shared with the callback, which may outlive a request that still waits.
  const std::shared_ptr<std::optional<bool>> answer_ =
      std::make_shared<std::optional<bool>>();
};

class CertificateDecisionsTest : public testing::Test {
 protected:
  CertificateDecisionsTest() { decisions_.SetHandler(&app_); }
  ~CertificateDecisionsTest() override { decisions_.SetHandler(nullptr); }
  void AcceptUntrusted() {
    Request request(decisions_, kPage, Untrusted());
    ASSERT_TRUE(decisions_.Accept(app_.questions.back().id));
    ASSERT_TRUE(request.accepted());
    app_.questions.clear();
  }
  App app_;
  CertificateDecisions decisions_{Lifetime::kSession};
};

TEST(CertificateErrorTest, KeyComesFromTheReportedConnection) {
  net::SSLInfo info;
  info.cert = net::ImportCertFromFile(net::GetTestCertsDirectory(), "ok_cert.pem");
  info.unverified_cert =
      net::ImportCertFromFile(net::GetTestCertsDirectory(), "expired_cert.pem");
  ASSERT_TRUE(info.cert && info.unverified_cert);
  info.cert_status = net::CERT_STATUS_DATE_INVALID;
  info.cert_error_peer = net::IPAddress(192, 168, 1, 5);
  auto error = MakeError(GURL("wss://NAS.home/socket"),
                         net::ERR_CERT_DATE_INVALID, info, false);
  EXPECT_EQ("nas.home", error.key.host);
  EXPECT_EQ(443, error.key.port);
  EXPECT_EQ(info.cert_error_peer, error.key.address);
  EXPECT_EQ(net::X509Certificate::CalculateFingerprint256(
                info.unverified_cert->cert_buffer()), error.key.leaf);
  EXPECT_TRUE(CanAccept(error));
  // What the server sent, not the chain that was built from it.
  EXPECT_THAT(error.certificates,
              ElementsAre(std::string(net::x509_util::CryptoBufferAsStringPiece(
                  info.unverified_cert->cert_buffer()))));
  EXPECT_FALSE(CanAccept(MakeError(GURL("https://nas.home:8443/"),
                                   net::ERR_CERT_DATE_INVALID, info, true)));
  info.is_fatal_cert_error = true;
  EXPECT_FALSE(CanAccept(MakeError(GURL("https://nas.home/"),
                                   net::ERR_CERT_DATE_INVALID, info, false)));
  info.is_fatal_cert_error = false;
  info.unverified_cert = nullptr;
  EXPECT_FALSE(CanAccept(MakeError(GURL("https://nas.home/"),
                                   net::ERR_CERT_DATE_INVALID, info, false)));
}

// Rule 1 and 3: every part of the key counts.
TEST_F(CertificateDecisionsTest, AnotherSiteCertificateOrAddressAsksAgain) {
  AcceptUntrusted();
  auto host = Untrusted("other.home"), port = Untrusted(), leaf = Untrusted(),
       address = Untrusted(), unknown = Untrusted();
  port.key.port = 8443;
  leaf.key.leaf.fill(2);
  address.key.address = net::IPAddress(203, 0, 113, 7);
  unknown.key.address.reset();
  uint64_t document = 100;
  for (const auto& error : {host, port, leaf, address, unknown}) {
    const size_t asked = app_.questions.size();
    Request request(decisions_, {.view = 1, .document = ++document}, error);
    EXPECT_TRUE(request.waiting());
    ASSERT_THAT(app_.questions, SizeIs(asked + 1));
    EXPECT_EQ(error.key, app_.questions.back().error.key);
    EXPECT_FALSE(decisions_.IsAccepted(error));
    EXPECT_TRUE(decisions_.Refuse(app_.questions.back().id, false));
    EXPECT_TRUE(request.refused());
  }
}

// Rule 2.
TEST_F(CertificateDecisionsTest, SameKeyContinuesInEveryView) {
  AcceptUntrusted();
  for (const auto& asker : {kResource, kReload, kOtherView}) {
    EXPECT_TRUE(Request(decisions_, asker, Untrusted()).accepted());
  }
  EXPECT_THAT(app_.questions, IsEmpty());
}

TEST_F(CertificateDecisionsTest, UnknownAddressMatchesOnlyItself) {
  auto unknown = Untrusted();
  unknown.key.address.reset();
  Request request(decisions_, kPage, unknown);
  ASSERT_TRUE(decisions_.Accept(app_.questions.back().id));
  EXPECT_TRUE(Request(decisions_, kReload, unknown).accepted());
  EXPECT_TRUE(decisions_.IsAccepted(unknown));
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted()));
}

// Rule 3, an additional error.
TEST_F(CertificateDecisionsTest, NewErrorAsksAgainAndFewerErrorsDoNot) {
  AcceptUntrusted();
  Request worse(decisions_, kPage, AlsoExpired());
  EXPECT_TRUE(worse.waiting());
  ASSERT_THAT(app_.questions, SizeIs(1));
  EXPECT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(worse.accepted());
  EXPECT_TRUE(Request(decisions_, kReload, AlsoExpired()).accepted());
  EXPECT_TRUE(Request(decisions_, kReload, Untrusted()).accepted());
  EXPECT_THAT(app_.questions, SizeIs(1));
}

// Rule 4.
TEST_F(CertificateDecisionsTest, ValidCertificateEndsTheAcceptForItsPortOnly) {
  AcceptUntrusted();
  decisions_.ForgetSite("nas.home", 8443);
  decisions_.ForgetSite("other.home", 443);
  EXPECT_TRUE(decisions_.IsAccepted(Untrusted()));
  decisions_.ForgetSite("nas.home", 443);
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted()));
  EXPECT_TRUE(Request(decisions_, kReload, Untrusted()).waiting());
  EXPECT_THAT(app_.questions, SizeIs(1));
}

// Rule 5 and section 4: refused first, reported once per document, and no
// answer for it exists, whatever the app sends.
TEST_F(CertificateDecisionsTest, ErrorsNobodyMayOverrideAreRefusedFirst) {
  auto fatal = Untrusted(), pinned = Untrusted(), pinned_bit = Untrusted(),
       revoked = Untrusted(), revoked_bit = Untrusted(),
       intercepted = Untrusted(), intercepted_bit = Untrusted(),
       incomplete = Untrusted(), no_status = Untrusted(), no_error = Untrusted();
  fatal.fatal = true;
  pinned.net_error = net::ERR_SSL_PINNED_KEY_NOT_IN_CERT_CHAIN;
  pinned_bit.status |= net::CERT_STATUS_PINNED_KEY_MISSING;
  revoked.net_error = net::ERR_CERT_REVOKED;
  revoked_bit.status |= net::CERT_STATUS_REVOKED;
  intercepted.net_error = net::ERR_CERT_KNOWN_INTERCEPTION_BLOCKED;
  intercepted_bit.status |= net::CERT_STATUS_KNOWN_INTERCEPTION_BLOCKED;
  incomplete.complete = false;
  no_status.status = 0;
  no_error.net_error = net::ERR_CONNECTION_RESET;
  uint64_t document = 100;
  for (const auto& error :
       {fatal, pinned, pinned_bit, revoked, revoked_bit, intercepted,
        intercepted_bit, incomplete, no_status, no_error}) {
    SCOPED_TRACE(testing::Message() << error.net_error << " " << error.status);
    app_.questions.clear();
    EXPECT_FALSE(CanAccept(error));
    const Asker asker{.view = 1, .document = ++document, .main_frame = true};
    std::vector<std::string> order;
    app_.answer = [&](uint64_t id) {
      order.push_back("told");
      EXPECT_FALSE(decisions_.Accept(id));
    };
    decisions_.Ask(asker, error, base::BindOnce([](std::vector<std::string>* out, bool accepted) {
      out->push_back(accepted ? "accepted" : "refused");
    }, &order));
    EXPECT_THAT(order, ElementsAre("refused", "told"));
    ASSERT_THAT(app_.questions, SizeIs(1));
    EXPECT_FALSE(app_.questions[0].can_accept);
    EXPECT_TRUE(Request(decisions_, asker, error).refused());
    EXPECT_THAT(app_.questions, SizeIs(1));
    EXPECT_FALSE(decisions_.IsAccepted(error));
  }
}

// An accept from before HSTS applied does not outlive it.
TEST_F(CertificateDecisionsTest, EarlierAcceptDoesNotCoverAFatalError) {
  AcceptUntrusted();
  auto fatal = Untrusted();
  fatal.fatal = true;
  EXPECT_FALSE(decisions_.IsAccepted(fatal));
  EXPECT_TRUE(Request(decisions_, kReload, fatal).refused());
}

// Rule 6.
TEST_F(CertificateDecisionsTest, WithoutAHandlerEverythingIsRefused) {
  AcceptUntrusted();
  Request open(decisions_, kPage, Untrusted("a.home"));
  Request queued(decisions_, kPage, Untrusted("b.home"));
  decisions_.SetHandler(nullptr);
  EXPECT_TRUE(open.refused());
  EXPECT_TRUE(queued.refused());
  EXPECT_TRUE(Request(decisions_, kReload, Untrusted("c.home")).refused());
  EXPECT_FALSE(decisions_.Accept(app_.questions.back().id));
  // Accepted decisions stay.
  EXPECT_TRUE(Request(decisions_, kReload, Untrusted()).accepted());
}

TEST(CertificateDecisionsDefaultTest, RefusesUntilAnAppAsksToDecide) {
  for (auto lifetime : {Lifetime::kSession, Lifetime::kDocument}) {
    CertificateDecisions decisions(lifetime);
    EXPECT_TRUE(Request(decisions, kPage, Untrusted()).refused());
    EXPECT_FALSE(decisions.IsAccepted(Untrusted()));
    // Not the app's refusal, so it is not remembered as one.
    App app;
    decisions.SetHandler(&app);
    Request request(decisions, kPage, Untrusted());
    EXPECT_TRUE(request.waiting());
    decisions.SetHandler(nullptr);
  }
}

TEST_F(CertificateDecisionsTest, ClosedViewAndSessionRefuse) {
  AcceptUntrusted();
  Request open(decisions_, kPage, Untrusted("a.home"));
  Request elsewhere(decisions_, kOtherView, Untrusted("b.home"));
  decisions_.CloseView(1);
  EXPECT_TRUE(open.refused());
  EXPECT_TRUE(elsewhere.waiting());
  EXPECT_THAT(app_.withdrawn, ElementsAre(app_.questions[0].id));
  EXPECT_TRUE(Request(decisions_, kReload, Untrusted()).refused());
  EXPECT_TRUE(Request(decisions_, {}, Untrusted()).refused());
  decisions_.Close();
  EXPECT_TRUE(elsewhere.refused());
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted()));
  EXPECT_TRUE(Request(decisions_, kOtherView, Untrusted()).refused());
  EXPECT_FALSE(decisions_.Accept(app_.questions[1].id));
}

TEST(CertificateDecisionsDefaultTest, DestructionAnswersEveryWaiter) {
  App app;
  auto decisions = std::make_unique<CertificateDecisions>(Lifetime::kSession);
  decisions->SetHandler(&app);
  Request open(*decisions, kPage, Untrusted("a.home"));
  Request queued(*decisions, kPage, Untrusted("b.home"));
  decisions.reset();
  EXPECT_TRUE(open.refused());
  EXPECT_TRUE(queued.refused());
}

// Rule 7.
TEST_F(CertificateDecisionsTest, RefusalLastsUntilTheDocumentIsReplaced) {
  Request request(decisions_, kResource, Untrusted());
  ASSERT_TRUE(decisions_.Refuse(app_.questions[0].id, false));
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted()).refused());
  EXPECT_THAT(app_.questions, SizeIs(1));
  Request navigation(decisions_, kReload, Untrusted());
  EXPECT_TRUE(navigation.waiting());
  EXPECT_THAT(app_.questions, SizeIs(2));
  decisions_.RetireDocument(kResource.document);
  Request after(decisions_, kResource, Untrusted());
  EXPECT_TRUE(after.waiting());
}

TEST_F(CertificateDecisionsTest, RefuseRestOfDocumentEndsItsQuestionsOnly) {
  Request first(decisions_, kPage, Untrusted("a.home"));
  Request queued(decisions_, kResource, Untrusted("b.home"));
  Request joined(decisions_, kOtherView, Untrusted("a.home"));
  ASSERT_THAT(app_.questions, SizeIs(1));
  ASSERT_TRUE(decisions_.Refuse(app_.questions[0].id, true));
  EXPECT_TRUE(first.refused());
  EXPECT_TRUE(queued.refused());
  EXPECT_TRUE(joined.refused());
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted("c.home")).refused());
  EXPECT_THAT(app_.questions, SizeIs(1));
  Request other(decisions_, kOtherView, Untrusted("c.home"));
  EXPECT_TRUE(other.waiting());
  Request navigation(decisions_, kReload, Untrusted("a.home"));
  EXPECT_TRUE(navigation.waiting());
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "c.home", "a.home"));
}

// The document the app was told about left. Its successor in the list of
// waiters must not lose its questions instead.
TEST_F(CertificateDecisionsTest, RefuseRestOfADocumentThatIsGone) {
  Request first(decisions_, kPage, Untrusted("a.home"));
  Request joined(decisions_, kOtherView, Untrusted("a.home"));
  decisions_.RetireDocument(kPage.document);
  EXPECT_TRUE(first.refused());
  EXPECT_THAT(app_.withdrawn, IsEmpty());
  ASSERT_TRUE(decisions_.Refuse(app_.questions[0].id, true));
  EXPECT_TRUE(joined.refused());
  Request later(decisions_, kOtherView, Untrusted("b.home"));
  EXPECT_TRUE(later.waiting());
}

// Rule 8.
TEST_F(CertificateDecisionsTest, RequestWithoutDocumentNeedsAnEarlierAccept) {
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted()));
  AcceptUntrusted();
  EXPECT_TRUE(decisions_.IsAccepted(Untrusted()));
  EXPECT_FALSE(decisions_.IsAccepted(AlsoExpired()));
  EXPECT_THAT(app_.questions, IsEmpty());
}

// Rule 9 and 10.
TEST_F(CertificateDecisionsTest, SessionAcceptOutlivesItsDocument) {
  AcceptUntrusted();
  decisions_.RetireDocument(kPage.document);
  EXPECT_TRUE(Request(decisions_, kOtherView, Untrusted()).accepted());
}

TEST(CertificateDecisionsDocumentTest, AcceptBelongsToItsDocument) {
  App app;
  CertificateDecisions decisions(Lifetime::kDocument);
  decisions.SetHandler(&app);
  Request page(decisions, kPage, Untrusted());
  Request other(decisions, kOtherView, Untrusted());
  // Not merged across documents.
  ASSERT_THAT(app.questions, SizeIs(2));
  ASSERT_TRUE(decisions.Accept(app.questions[0].id));
  EXPECT_TRUE(page.accepted());
  EXPECT_TRUE(other.waiting());
  EXPECT_TRUE(Request(decisions, kResource, Untrusted()).accepted());
  EXPECT_FALSE(decisions.IsAccepted(Untrusted()));
  Request next(decisions, kReload, Untrusted());
  EXPECT_TRUE(next.waiting());
  decisions.RetireDocument(kPage.document);
  Request stale(decisions, kResource, Untrusted());
  EXPECT_FALSE(stale.accepted());
  decisions.SetHandler(nullptr);
}

TEST_F(CertificateDecisionsTest, SameKeyAsksOnceForAllWaiters) {
  Request first(decisions_, kPage, Untrusted());
  Request second(decisions_, kResource, Untrusted());
  Request third(decisions_, kOtherView, Untrusted());
  ASSERT_THAT(app_.questions, SizeIs(1));
  EXPECT_TRUE(app_.questions[0].can_accept);
  EXPECT_EQ(1u, app_.questions[0].asker.view);
  ASSERT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(first.accepted() && second.accepted() && third.accepted());
}

// An accept must not cover an error the app was not told about.
TEST_F(CertificateDecisionsTest, WorseErrorDoesNotJoinAnOpenQuestion) {
  Request open(decisions_, kPage, Untrusted());
  Request worse(decisions_, kOtherView, AlsoExpired());
  ASSERT_THAT(app_.questions, SizeIs(2));
  ASSERT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(open.accepted());
  EXPECT_TRUE(worse.waiting());
}

TEST_F(CertificateDecisionsTest, OneOpenQuestionPerViewAndMainFrameFirst) {
  Request open(decisions_, kResource, Untrusted("a.home"));
  Request resource(decisions_, kResource, Untrusted("b.home"));
  Request navigation(decisions_, kReload, Untrusted("c.home"));
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home"));
  Request elsewhere(decisions_, kOtherView, Untrusted("d.home"));
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "d.home"));
  ASSERT_TRUE(decisions_.Refuse(app_.questions[0].id, false));
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "d.home", "c.home"));
  EXPECT_TRUE(resource.waiting());
  ASSERT_TRUE(decisions_.Accept(app_.questions[2].id));
  EXPECT_TRUE(navigation.accepted());
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "d.home", "c.home", "b.home"));
}

// A page that queues many hosts can't hold back another view's question.
TEST_F(CertificateDecisionsTest, QueuedQuestionOpensForAnotherView) {
  Request open(decisions_, kResource, Untrusted("a.home"));
  Request queued(decisions_, kResource, Untrusted());
  Request navigation(decisions_, kOtherView, Untrusted());
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "nas.home"));
  EXPECT_EQ(2u, app_.questions[1].asker.view);
  EXPECT_TRUE(app_.questions[1].asker.main_frame);
  ASSERT_TRUE(decisions_.Accept(app_.questions[1].id));
  EXPECT_TRUE(queued.accepted() && navigation.accepted());
  EXPECT_TRUE(open.waiting());
}

TEST_F(CertificateDecisionsTest, WithdrawnOnlyWhenNobodyWaits) {
  Request first(decisions_, kPage, Untrusted());
  Request second(decisions_, kOtherView, Untrusted());
  const auto id = app_.questions[0].id;
  decisions_.RetireDocument(kPage.document);
  EXPECT_TRUE(first.refused());
  EXPECT_TRUE(second.waiting());
  EXPECT_THAT(app_.withdrawn, IsEmpty());
  decisions_.RetireDocument(kOtherView.document);
  EXPECT_TRUE(second.refused());
  EXPECT_THAT(app_.withdrawn, ElementsAre(id));
  // Nothing is stored for a late answer.
  EXPECT_FALSE(decisions_.Accept(id));
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted()));
}

TEST_F(CertificateDecisionsTest, AnswersAreSingleUseAndIdsOnlyRise) {
  EXPECT_FALSE(decisions_.Accept(0));
  EXPECT_FALSE(decisions_.Accept(1));
  Request first(decisions_, kPage, Untrusted("a.home"));
  Request queued(decisions_, kPage, Untrusted("b.home"));
  const auto id = app_.questions[0].id;
  EXPECT_FALSE(decisions_.Accept(0));  // The queued question has no ID yet.
  EXPECT_FALSE(decisions_.Accept(id + 1));
  EXPECT_FALSE(decisions_.Refuse(id + 1, true));
  EXPECT_TRUE(first.waiting() && queued.waiting());
  EXPECT_TRUE(decisions_.Refuse(id, false));
  EXPECT_FALSE(decisions_.Accept(id));
  EXPECT_FALSE(decisions_.Refuse(id, false));
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted("a.home")));
  EXPECT_GT(app_.questions[1].id, id);
}

// The app hears of a popup's question only after it knows the popup.
TEST_F(CertificateDecisionsTest, HeldViewAsksAfterItsRelease) {
  auto fatal = Untrusted("fatal.home");
  fatal.fatal = true;
  decisions_.HoldView(kPage.view);
  Request refused(decisions_, kPage, fatal);
  Request held(decisions_, kPage, Untrusted());
  EXPECT_TRUE(refused.refused());
  EXPECT_TRUE(held.waiting());
  EXPECT_THAT(app_.questions, IsEmpty());
  decisions_.ReleaseView(kPage.view);
  EXPECT_THAT(app_.Hosts(), ElementsAre("fatal.home", "nas.home"));
  EXPECT_LT(app_.questions[0].id, app_.questions[1].id);
  EXPECT_TRUE(decisions_.Accept(app_.questions[1].id));
  EXPECT_TRUE(held.accepted());
}

TEST_F(CertificateDecisionsTest, HeldViewSharesAnAnswerButNeverNamesItself) {
  decisions_.HoldView(kPage.view);
  Request held(decisions_, kPage, Untrusted());
  Request other(decisions_, kOtherView, Untrusted());
  ASSERT_THAT(app_.questions, SizeIs(1));
  EXPECT_EQ(kOtherView.view, app_.questions[0].asker.view);
  EXPECT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(held.accepted() && other.accepted());
}

TEST_F(CertificateDecisionsTest, HeldViewThatEndsIsNeverMentioned) {
  auto fatal = Untrusted("fatal.home");
  fatal.fatal = true;
  decisions_.HoldView(kPage.view);
  Request refused(decisions_, kPage, fatal);
  Request held(decisions_, kPage, Untrusted());
  decisions_.CloseView(kPage.view);
  EXPECT_TRUE(held.refused());
  decisions_.ReleaseView(kPage.view);
  EXPECT_THAT(app_.questions, IsEmpty());
  EXPECT_THAT(app_.withdrawn, IsEmpty());
}

TEST_F(CertificateDecisionsTest, HeldViewIsRefusedWithoutAHandler) {
  decisions_.HoldView(kPage.view);
  Request held(decisions_, kPage, Untrusted());
  decisions_.SetHandler(nullptr);
  EXPECT_TRUE(held.refused());
}

constexpr Asker kOtherResource{.view = 2, .document = 20};

// Two views, one certificate: what one document refuses never comes back to it
// through a question that another view was asked.
TEST_F(CertificateDecisionsTest, RefusedDocumentLeavesTheQuestionsOfOthers) {
  Request own(decisions_, kOtherResource, Untrusted("b.home"));
  Request first(decisions_, kPage, Untrusted("a.home"));
  Request joined(decisions_, kOtherResource, Untrusted("a.home"));
  ASSERT_THAT(app_.Hosts(), ElementsAre("b.home", "a.home"));
  ASSERT_TRUE(decisions_.Refuse(app_.questions[0].id, true));
  EXPECT_TRUE(own.refused());
  EXPECT_TRUE(joined.refused());
  EXPECT_TRUE(first.waiting());
  EXPECT_THAT(app_.withdrawn, IsEmpty());
  ASSERT_TRUE(decisions_.Accept(app_.questions[1].id));
  EXPECT_TRUE(first.accepted());
  // The accept counts for the session, but not for the refused document.
  EXPECT_TRUE(Request(decisions_, kOtherResource, Untrusted("a.home")).refused());
}

TEST_F(CertificateDecisionsTest, WaitingViewRefusesTheRestBeforeTheOtherAccepts) {
  Request first(decisions_, kPage, Untrusted("a.home"));
  Request joined(decisions_, kOtherResource, Untrusted("a.home"));
  Request own(decisions_, kOtherResource, Untrusted("b.home"));
  ASSERT_THAT(app_.Hosts(), ElementsAre("a.home", "b.home"));
  EXPECT_EQ(2u, app_.questions[1].asker.view);
  ASSERT_TRUE(decisions_.Refuse(app_.questions[1].id, true));
  EXPECT_TRUE(joined.refused() && own.refused());
  ASSERT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(first.accepted());
}

TEST_F(CertificateDecisionsTest, RefusedKeyLeavesTheQuestionsOfOthers) {
  Request first(decisions_, kPage, Untrusted());
  Request worse(decisions_, kOtherResource, AlsoExpired());
  Request joined(decisions_, kOtherResource, Untrusted());
  ASSERT_THAT(app_.questions, SizeIs(2));
  ASSERT_TRUE(decisions_.Refuse(app_.questions[1].id, false));
  EXPECT_TRUE(worse.refused());
  EXPECT_TRUE(joined.refused());
  ASSERT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(first.accepted());
}

// Another view can keep a question open whose own page was stopped meanwhile.
TEST_F(CertificateDecisionsTest, StoppedPageThatTheAppWasToldAboutIsRefused) {
  Request before(decisions_, kOtherView, Untrusted("accepted.home"));
  ASSERT_TRUE(decisions_.Accept(app_.questions[0].id));
  Request named(decisions_, kResource, Untrusted());
  Request joined(decisions_, kOtherResource, Untrusted());
  decisions_.StopView(kResource.view);
  ASSERT_TRUE(named.refused() && joined.waiting());
  ASSERT_TRUE(decisions_.Refuse(app_.questions[1].id, true));
  EXPECT_TRUE(joined.refused());
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted("b.home")).refused());
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted("accepted.home")).refused());
  // Only that page: neither the next one in the view nor the one that also waited.
  EXPECT_TRUE(Request(decisions_, kReload, Untrusted("accepted.home")).accepted());
  EXPECT_TRUE(Request(decisions_, kOtherResource, Untrusted("b.home")).waiting());
  EXPECT_THAT(app_.questions, SizeIs(3));
}

TEST_F(CertificateDecisionsTest, StoppedPageKeepsARefusalOfOneCertificate) {
  Request named(decisions_, kResource, Untrusted());
  Request joined(decisions_, kOtherResource, Untrusted());
  decisions_.StopView(kResource.view);
  ASSERT_TRUE(decisions_.Refuse(app_.questions[0].id, false));
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted()).refused());
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted("b.home")).waiting());
}

TEST_F(CertificateDecisionsTest, RefusalKeepsNothingOfADocumentThatIsGone) {
  Request named(decisions_, kResource, Untrusted());
  Request joined(decisions_, kOtherResource, Untrusted());
  decisions_.RetireDocument(kResource.document);
  ASSERT_TRUE(decisions_.Refuse(app_.questions[0].id, true));
  EXPECT_TRUE(joined.refused());
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted()).waiting());
}

TEST_F(CertificateDecisionsTest, QuestionThatARefusalEmptiesIsWithdrawn) {
  Request first(decisions_, kPage, Untrusted());
  Request worse(decisions_, kOtherView, AlsoExpired());
  Request joined(decisions_, kPage, AlsoExpired());
  ASSERT_THAT(app_.questions, SizeIs(2));
  ASSERT_TRUE(decisions_.Refuse(app_.questions[1].id, false));
  EXPECT_TRUE(first.refused() && worse.refused() && joined.refused());
  EXPECT_THAT(app_.withdrawn, ElementsAre(app_.questions[0].id));
  EXPECT_FALSE(decisions_.Accept(app_.questions[0].id));
}

// HSTS can begin to apply while the first request still waits.
TEST_F(CertificateDecisionsTest, ErrorNobodyMayOverrideEndsTheWaitForItsKey) {
  Request first(decisions_, kPage, Untrusted());
  Request joined(decisions_, kOtherResource, Untrusted());
  auto fatal = Untrusted();
  fatal.fatal = true;
  Request protected_now(decisions_, kOtherResource, fatal);
  EXPECT_TRUE(protected_now.refused());
  EXPECT_TRUE(joined.refused());
  ASSERT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(first.accepted());
}

// Waiting for another view's answer does not hold back a view's own question.
TEST_F(CertificateDecisionsTest, OnlyTheViewThatTheAppWasToldAboutIsBusy) {
  Request first(decisions_, kPage, Untrusted("a.home"));
  Request joined(decisions_, kOtherResource, Untrusted("a.home"));
  constexpr Asker kNavigation{.view = 2, .document = 21, .main_frame = true};
  Request navigation(decisions_, kNavigation, Untrusted("b.home"));
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "b.home"));
  // Still one open question for each view.
  Request third(decisions_, kResource, Untrusted("c.home"));
  Request fourth(decisions_, kOtherResource, Untrusted("d.home"));
  EXPECT_THAT(app_.questions, SizeIs(2));
  ASSERT_TRUE(decisions_.Accept(app_.questions[1].id));
  EXPECT_TRUE(navigation.accepted());
  ASSERT_THAT(app_.Hosts(), ElementsAre("a.home", "b.home", "d.home"));
  ASSERT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(first.accepted() && joined.accepted());
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "b.home", "d.home", "c.home"));
}

// The prompt that the app shows for a view stays the only one, also when just
// another view still waits for its answer.
TEST_F(CertificateDecisionsTest, QuestionOfAReplacedDocumentStillCountsForItsView) {
  Request first(decisions_, kPage, Untrusted("a.home"));
  Request joined(decisions_, kOtherView, Untrusted("a.home"));
  decisions_.RetireDocument(kPage.document);
  Request navigation(decisions_, kReload, Untrusted("b.home"));
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home"));
  ASSERT_TRUE(decisions_.Refuse(app_.questions[0].id, false));
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "b.home"));
  EXPECT_TRUE(navigation.waiting());
}

TEST_F(CertificateDecisionsTest, WaiterThatEndsLeavesTheQuestionOfAnother) {
  uint64_t document = 100;
  decisions_.ShowDocument(2, 99);
  const std::vector<std::function<void(uint64_t)>> ends = {
      [&](uint64_t gone) { decisions_.RetireDocument(gone); },
      [&](uint64_t) { decisions_.StopView(2); },
      [&](uint64_t) { decisions_.ShowDocument(2, 0); },
      [&](uint64_t) { decisions_.CloseView(2); },
  };
  for (const auto& end : ends) {
    const auto host = "host" + std::to_string(++document) + ".home";
    const Asker other{.view = 2, .document = document};
    decisions_.ShowDocument(2, document);
    Request first(decisions_, kPage, Untrusted(host));
    Request joined(decisions_, other, Untrusted(host));
    const auto id = app_.questions.back().id;
    end(document);
    EXPECT_TRUE(joined.refused()) << host;
    EXPECT_TRUE(first.waiting()) << host;
    EXPECT_TRUE(decisions_.Accept(id)) << host;
    EXPECT_TRUE(first.accepted()) << host;
  }
  EXPECT_THAT(app_.withdrawn, IsEmpty());
}

// The site can show both certificates, for example from two machines. An open
// question is still about the one that its requests received.
TEST_F(CertificateDecisionsTest, ValidCertificateLeavesOpenQuestions) {
  Request first(decisions_, kPage, Untrusted());
  Request joined(decisions_, kOtherView, Untrusted());
  decisions_.ForgetSite("nas.home", 443);
  EXPECT_TRUE(first.waiting() && joined.waiting());
  ASSERT_TRUE(decisions_.Accept(app_.questions[0].id));
  EXPECT_TRUE(first.accepted() && joined.accepted());
}

// The old page can live on in the back-forward cache.
TEST_F(CertificateDecisionsTest, ReplacedPageNoLongerWaitsOrAsks) {
  decisions_.ShowDocument(1, kResource.document);
  Request resource(decisions_, kResource, Untrusted("a.home"));
  Request navigation(decisions_, kReload, Untrusted("b.home"));
  ASSERT_THAT(app_.Hosts(), ElementsAre("a.home"));
  decisions_.ShowDocument(1, 12);  // Another navigation than kReload.
  EXPECT_TRUE(resource.refused());
  EXPECT_THAT(app_.withdrawn, ElementsAre(app_.questions[0].id));
  EXPECT_TRUE(navigation.waiting());
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "b.home"));
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted("c.home")).refused());
  // Restored, it may ask again. Nothing was held against it.
  EXPECT_TRUE(decisions_.Refuse(app_.questions[1].id, false));
  decisions_.ShowDocument(1, kResource.document);
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted("a.home")).waiting());
}

TEST_F(CertificateDecisionsTest, LostPageNoLongerWaits) {
  decisions_.ShowDocument(1, kResource.document);
  Request resource(decisions_, kResource, Untrusted("a.home"));
  Request navigation(decisions_, kReload, Untrusted("b.home"));
  decisions_.ShowDocument(1, 0);
  EXPECT_TRUE(resource.refused());
  EXPECT_TRUE(navigation.waiting());
}

TEST_F(CertificateDecisionsTest, StoppedViewWithdrawsAndMayAskAgain) {
  Request resource(decisions_, kResource, Untrusted());
  Request other(decisions_, kOtherView, Untrusted("b.home"));
  decisions_.StopView(kResource.view);
  EXPECT_TRUE(resource.refused());
  EXPECT_THAT(app_.withdrawn, ElementsAre(app_.questions[0].id));
  EXPECT_TRUE(other.waiting());
  EXPECT_TRUE(Request(decisions_, kResource, Untrusted()).waiting());
}

TEST_F(CertificateDecisionsTest, HandlerMayAnswerAtOnce) {
  app_.answer = [&](uint64_t id) { decisions_.Accept(id); };
  EXPECT_TRUE(Request(decisions_, kPage, Untrusted("a.home")).accepted());
  app_.answer = [&](uint64_t id) { decisions_.Refuse(id, true); };
  EXPECT_TRUE(Request(decisions_, kPage, Untrusted("b.home")).refused());
  EXPECT_THAT(app_.Hosts(), ElementsAre("a.home", "b.home"));
}
}  // namespace
}  // namespace alloy::guest::certificates
