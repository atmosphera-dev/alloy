// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Which news about the trusted certificates counts as a change. The network service
// closes the idle connections of a context at each change that its verifier reports.
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "base/run_loop.h"
#include "base/test/task_environment.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/base/ip_address.h"
#include "net/base/net_errors.h"
#include "net/cert/cert_verifier.h"
#include "net/cert/cert_verify_result.h"
#include "net/cert/x509_certificate.h"
#include "net/cert/x509_util.h"
#include "net/log/net_log_source.h"
#include "net/log/net_log_source_type.h"
#include "net/test/cert_builder.h"
#include "services/cert_verifier/cert_verifier_service_factory.h"
#include "services/cert_verifier/public/mojom/cert_verifier_service_factory.mojom.h"
#include "services/network/public/mojom/cert_verifier_service_updater.mojom.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::site_records {
namespace {
namespace mojom = cert_verifier::mojom;
using Certificates = mojom::AdditionalCertificates;

std::vector<uint8_t> Bytes(net::CertBuilder& builder) {
  const auto bytes = net::x509_util::CryptoBufferAsSpan(builder.GetX509Certificate()->cert_buffer());
  return {bytes.begin(), bytes.end()};
}

// The verifier of one network context, as the network service sees it.
class Verifier final : public mojom::CertVerifierServiceClient {
 public:
  explicit Verifier(mojom::CertVerifierServiceFactory& factory, bool wait_for_update) {
    auto params = mojom::CertVerifierCreationParams::New();
    params->wait_for_update = wait_for_update;
    factory.GetNewCertVerifier(service_.BindNewPipeAndPassReceiver(),
        updater_.BindNewPipeAndPassReceiver(), client_.BindNewPipeAndPassRemote(), std::move(params));
  }
  void OnCertVerifierChanged() override { ++changes; }
  void Send(const Certificates& certificates) {
    updater_->UpdateAdditionalCertificates(certificates.Clone());
    updater_.FlushForTesting();
    client_.FlushForTesting();
  }
  // Runs `asked` once the question is on its way.
  int Verify(net::CertBuilder& leaf, std::function<void()> asked = {}) {
    struct Answer final : mojom::CertVerifierRequest {
      void Complete(const net::CertVerifyResult&, int32_t error) override { result = error; loop.Quit(); }
      int result = net::ERR_IO_PENDING;
      base::RunLoop loop;
    } answer;
    mojo::Receiver<mojom::CertVerifierRequest> receiver(&answer);
    service_->Verify(net::CertVerifier::RequestParams(leaf.GetX509Certificate(), "www.example.com", 0, "", ""),
        net::NetLogSource(net::NetLogSourceType::CERT_VERIFIER_JOB, 1, base::TimeTicks::Now()),
        receiver.BindNewPipeAndPassRemote());
    service_.FlushForTesting();
    EXPECT_EQ(net::ERR_IO_PENDING, answer.result);
    if (asked) asked();
    if (answer.result == net::ERR_IO_PENDING) answer.loop.Run();
    return answer.result;
  }
  int changes = 0;

 private:
  mojo::Remote<mojom::CertVerifierService> service_;
  mojo::Remote<mojom::CertVerifierServiceUpdater> updater_;
  mojo::Receiver<mojom::CertVerifierServiceClient> client_{this};
};

class CertificateTrustTest : public testing::Test {
 protected:
  CertificateTrustTest() {
    factory_impl_ = std::make_unique<cert_verifier::CertVerifierServiceFactoryImpl>(
        factory_.BindNewPipeAndPassReceiver());
    std::tie(leaf_, middle_, root_) = net::CertBuilder::CreateSimpleChain3();
    std::tie(other_leaf_, other_middle_, other_root_) = net::CertBuilder::CreateSimpleChain3();
    // Something in every field, so that every field can lose it.
    trust_.all_certificates = {Bytes(*middle_)};
    trust_.trust_anchors = {Bytes(*root_)};
    trust_.trust_anchors_with_enforced_constraints = {Bytes(*other_middle_)};
    trust_.trust_anchors_with_additional_constraints.push_back(Constrained(*other_root_));
    trust_.trust_anchors_and_leafs.push_back(Constrained(*other_root_));
    trust_.trust_leafs.push_back(Constrained(*other_leaf_));
    trust_.distrusted_spkis = {{1, 2, 3}};
  }
  static mojom::CertWithConstraintsPtr Constrained(net::CertBuilder& builder) {
    return mojom::CertWithConstraints::New(Bytes(builder), std::vector<std::string>{"one.test"},
        [] { std::vector<mojom::CIDRPtr> ranges;
             ranges.push_back(mojom::CIDR::New(net::IPAddress(10, 0, 0, 0), net::IPAddress(255, 0, 0, 0)));
             return ranges; }());
  }
  base::test::TaskEnvironment tasks_{base::test::TaskEnvironment::MainThreadType::IO};
  mojo::Remote<mojom::CertVerifierServiceFactory> factory_;
  std::unique_ptr<cert_verifier::CertVerifierServiceFactoryImpl> factory_impl_;
  std::unique_ptr<net::CertBuilder> leaf_, middle_, root_, other_leaf_, other_middle_, other_root_;
  Certificates trust_;
};

TEST_F(CertificateTrustTest, ANewContextIsNoChangeForTheOthers) {
  Verifier first(*factory_, true), second(*factory_, true);
  first.Send(trust_); second.Send(trust_);
  EXPECT_EQ(1, first.changes); EXPECT_EQ(1, second.changes);
  // A profile tells all its verifiers when one of them is new.
  Verifier added(*factory_, true);
  EXPECT_EQ(net::OK, added.Verify(*leaf_, [&] {
    for (auto* verifier : {&first, &second, &added}) verifier->Send(trust_);
  }));
  EXPECT_EQ(1, added.changes);
  EXPECT_EQ(1, first.changes); EXPECT_EQ(1, second.changes);
  EXPECT_EQ(net::OK, first.Verify(*leaf_)); EXPECT_EQ(net::OK, second.Verify(*leaf_));
}

TEST_F(CertificateTrustTest, EveryDifferenceIsAChangeInEveryContext) {
  using Edit = std::function<void(Certificates&)>;
  const auto more = Bytes(*other_leaf_);
  const std::vector<std::pair<const char*, Edit>> edits = {
      {"certificate added", [&](auto& c) { c.all_certificates.push_back(more); }},
      {"certificate removed", [&](auto& c) { c.all_certificates.clear(); }},
      {"anchor added", [&](auto& c) { c.trust_anchors.push_back(more); }},
      {"anchor removed", [&](auto& c) { c.trust_anchors.clear(); }},
      {"anchor replaced", [&](auto& c) { c.trust_anchors[0] = more; }},
      {"enforced anchor added", [&](auto& c) { c.trust_anchors_with_enforced_constraints.push_back(more); }},
      {"enforced anchor removed", [&](auto& c) { c.trust_anchors_with_enforced_constraints.clear(); }},
      {"constrained anchor removed", [&](auto& c) { c.trust_anchors_with_additional_constraints.clear(); }},
      {"name added", [&](auto& c) {
        c.trust_anchors_with_additional_constraints[0]->permitted_dns_names.push_back("two.test"); }},
      {"names removed", [&](auto& c) {
        c.trust_anchors_with_additional_constraints[0]->permitted_dns_names.clear(); }},
      {"range changed", [&](auto& c) {
        c.trust_anchors_with_additional_constraints[0]->permitted_cidrs[0]->mask = net::IPAddress(255, 255, 0, 0); }},
      {"ranges removed", [&](auto& c) {
        c.trust_anchors_with_additional_constraints[0]->permitted_cidrs.clear(); }},
      {"anchor or leaf removed", [&](auto& c) { c.trust_anchors_and_leafs.clear(); }},
      {"its name changed", [&](auto& c) { c.trust_anchors_and_leafs[0]->permitted_dns_names[0] = "two.test"; }},
      {"leaf removed", [&](auto& c) { c.trust_leafs.clear(); }},
      {"its certificate changed", [&](auto& c) { c.trust_leafs[0]->certificate = Bytes(*leaf_); }},
      {"key distrusted", [&](auto& c) { c.distrusted_spkis.push_back({4, 5, 6}); }},
      {"key no longer distrusted", [&](auto& c) { c.distrusted_spkis.clear(); }},
      {"system certificates", [&](auto& c) { c.include_system_trust_store = !c.include_system_trust_store; }},
  };
  Verifier first(*factory_, true), second(*factory_, true);
  first.Send(trust_); second.Send(trust_);
  int changes = 1;
  for (const auto& [name, edit] : edits) {
    SCOPED_TRACE(name);
    auto changed = trust_.Clone();
    edit(*changed);
    for (const Certificates* next : std::initializer_list<const Certificates*>{changed.get(), &trust_}) {
      ++changes;
      for (auto* verifier : {&first, &second}) {
        verifier->Send(*next); EXPECT_EQ(changes, verifier->changes);
        verifier->Send(*next); EXPECT_EQ(changes, verifier->changes);
      }
    }
  }
}

TEST_F(CertificateTrustTest, AWithdrawnAnchorIsNoLongerTrusted) {
  Verifier verifier(*factory_, false);
  verifier.Send(trust_);
  EXPECT_EQ(net::OK, verifier.Verify(*leaf_));
  auto withdrawn = trust_.Clone();
  withdrawn->trust_anchors.clear();
  verifier.Send(*withdrawn);
  EXPECT_EQ(2, verifier.changes);
  EXPECT_EQ(net::ERR_CERT_AUTHORITY_INVALID, verifier.Verify(*leaf_));
}
}  // namespace
}  // namespace alloy::site_records
