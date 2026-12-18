// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "services/network/alloy_guard.h"
#include "services/network/alloy_capability.h"

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/json/json_reader.h"
#include "base/memory/scoped_refptr.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/test/test_simple_task_runner.h"
#include "net/base/ip_address.h"
#include "net/base/ip_endpoint.h"
#include "services/network/p2p/alloy_udp_policy.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/mojom/p2p.mojom.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace network {
namespace {
using C = AlloyGuard::TrafficClass;
using Op = AlloyGuard::Operation;

class AlloyGuardTest : public testing::Test {
 protected:
  base::test::TaskEnvironment tasks_;
};

TEST_F(AlloyGuardTest, PinnedCatalogDefaultDeny) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  const std::set<std::string_view> allowed = {
      "blink_resource_loader", "navigation_url_loader",
      "renderer_initiated_download", "service_worker_script_load",
      "service_worker_update_checker", "websocket_stream",
      "websocket_basic_stream", "webrtc_peer_connection",
      "webrtc_rtc_transport", "alloy_webrtc_manager",
      "alloy_webtransport_page", "favicon_loader", "alloy_app_adblock_subscription",
      "alloy_app_embedder_asset", "alloy_app_download"};
  EXPECT_GE(guard->Catalog().size(), 599u);
  for (const auto& entry : guard->Catalog()) {
    SCOPED_TRACE(entry.id);
    EXPECT_EQ(guard->Decide(entry.hash, "https://test.invalid/", "catalog").allowed,
              allowed.contains(entry.id));
    EXPECT_EQ(guard->Classify(entry.hash).annotation_id, entry.id);
  }
}

TEST_F(AlloyGuardTest, ClassesAndMissingAnnotations) {
  const std::pair<std::string_view, C> rows[] = {
      {"blink_resource_loader", C::kPageLoad},
      {"renderer_initiated_download", C::kPageDownload},
      {"service_worker_update_checker", C::kServiceWorker},
      {"websocket_stream", C::kWebSocket},
      {"alloy_webtransport_page", C::kWebTransport},
      {"webrtc_peer_connection", C::kWebRtc},
      {"webrtc_rtc_transport", C::kWebRtc},
      {"favicon_loader", C::kOnBehalfOfPage},
      {"alloy_guard_canary", C::kBrowserService},
      {"missing", C::kUnannotated}, {"undefined", C::kUnannotated}};
  auto guard = base::MakeRefCounted<AlloyGuard>();
  for (const auto& [id, category] : rows)
    EXPECT_EQ(guard->Classify(guard->Hash(id)).traffic_class, category);
  for (int hash : {0, guard->Hash("missing"), guard->Hash("undefined"), -1})
    EXPECT_FALSE(guard->Decide(hash, "endpoint", "missing").allowed);
  EXPECT_TRUE(guard->DecideRequest(guard->Hash("blink_resource_loader"),
                                  "page", "boundary", -1).allowed);
  EXPECT_FALSE(guard->DecideRequest(guard->Hash("reporting"), "collector",
                                   "boundary", guard->Hash("navigation_url_loader")).allowed);
}

TEST_F(AlloyGuardTest, ReviewedAppPurposesAdmitOnlyTheirOwnTraffic) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  constexpr std::string_view url = "https://example.com/asset";
  for (std::string_view id : {"alloy_app_adblock_subscription",
                              "alloy_app_embedder_asset",
                              "alloy_app_download"}) {
    SCOPED_TRACE(id);
    const int owner = AlloyGuard::Hash(id);
    const auto initial = guard->DecideRequest(owner, url, "URLLoader");
    EXPECT_TRUE(initial.allowed);
    EXPECT_EQ(initial.traffic_class, C::kBrowserService);
    EXPECT_EQ(initial.annotation_id, id);
    EXPECT_TRUE(guard->DecideRequestFromFactory(owner, url, "Factory", true,
                                               owner).allowed);
    EXPECT_EQ(guard->DecideRequestFromFactory(owner, url, "Factory", false,
                                             owner).reason,
              AlloyGuard::BlockReason::kBypassClosed);

    const auto dns = guard->Decide(AlloyGuard::Hash("alloy_native_dns"),
                                   "example.com", "HostResolver",
                                   Op::kOwnedDns, owner);
    EXPECT_TRUE(dns.allowed);
    EXPECT_EQ(dns.traffic_class, C::kBrowserService);
    EXPECT_EQ(dns.originating_annotation_id, id);
    EXPECT_FALSE(guard->Decide(owner, "example.com", "HostResolver",
                               Op::kStandaloneDns).allowed);
    EXPECT_FALSE(guard->DecideRequest(AlloyGuard::Hash("navigation_url_loader"),
                                      url, "URLLoader", owner).allowed);
  }
  for (std::string_view id : {"missing", "reporting",
                              "alloy_app_unreviewed_purpose"}) {
    SCOPED_TRACE(id);
    EXPECT_FALSE(guard->DecideRequest(AlloyGuard::Hash(id), url,
                                      "URLLoader").allowed);
  }
}

TEST_F(AlloyGuardTest, AppPurposeParentalDenialsDeliverTransientEvents) {
  using Reason = AlloyGuard::BlockReason;
  auto guard = base::MakeRefCounted<AlloyGuard>();
  std::vector<AlloyGuard::BlockEvent> events;
  guard->SetBlockEventObserver(
      base::SequencedTaskRunner::GetCurrentDefault(),
      base::BindLambdaForTesting(
          [&](AlloyGuard::BlockEvent event) { events.push_back(std::move(event)); }));
  constexpr std::string_view url = "https://files.example.com/asset";
  const int owner = AlloyGuard::Hash("alloy_app_embedder_asset");

  ASSERT_TRUE(guard->SetParentalPolicy({AlloyGuard::ClassBit(C::kBrowserService),
                                       {}}));
  EXPECT_EQ(guard->DecideRequest(owner, url, "URLLoader").reason,
            Reason::kParentalPolicyDenied);
  ASSERT_TRUE(guard->SetParentalPolicy({0, {"example.com"}}));
  EXPECT_EQ(guard->DecideRequest(owner, url, "Redirect").reason,
            Reason::kParentalPolicyDenied);
  EXPECT_EQ(guard->Decide(AlloyGuard::Hash("alloy_native_dns"),
                          "files.example.com", "HostResolver", Op::kOwnedDns,
                          owner).reason,
            Reason::kParentalPolicyDenied);
  EXPECT_TRUE(events.empty());
  tasks_.RunUntilIdle();
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events[0].entry_point, "URLLoader");
  EXPECT_EQ(events[1].entry_point, "Redirect");
  EXPECT_EQ(events[2].entry_point, "HostResolver");
  for (const auto& event : events) {
    EXPECT_EQ(event.reason, Reason::kParentalPolicyDenied);
    EXPECT_EQ(event.traffic_class, C::kBrowserService);
  }
}

TEST_F(AlloyGuardTest, AppDownloadContinuationsPreserveNonPageOwnership) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  constexpr std::string_view url = "https://example.com/archive";
  const int app_download = AlloyGuard::Hash("alloy_app_download");
  EXPECT_FALSE(net::IsAlloyPageDownloadOwner(app_download));
  EXPECT_FALSE(guard->DecideRequestFromFactory(app_download, url, "Factory",
                                              true, 0).allowed);
  for (std::string_view id : {"download_manager_resume", "parallel_download_job"}) {
    SCOPED_TRACE(id);
    const int transport = AlloyGuard::Hash(id);
    const auto app = guard->DecideRequest(transport, url, "download", app_download);
    EXPECT_TRUE(app.allowed);
    EXPECT_EQ(app.traffic_class, C::kBrowserService);
    EXPECT_EQ(app.originating_annotation_id, "alloy_app_download");
    const auto page = guard->DecideRequest(
        transport, url, "download", AlloyGuard::Hash("navigation_url_loader"));
    EXPECT_TRUE(page.allowed);
    EXPECT_EQ(page.traffic_class, C::kPageDownload);
    for (int invalid : {0, AlloyGuard::Hash("alloy_app_embedder_asset"),
                        AlloyGuard::Hash("alloy_app_adblock_subscription")}) {
      EXPECT_FALSE(guard->DecideRequest(transport, url, "download", invalid).allowed);
    }
    ASSERT_TRUE(guard->SetParentalPolicy({AlloyGuard::ClassBit(C::kBrowserService),
                                         {}}));
    EXPECT_EQ(guard->DecideRequest(transport, url, "download", app_download).reason,
              AlloyGuard::BlockReason::kParentalPolicyDenied);
    EXPECT_TRUE(guard->DecideRequest(
        transport, url, "download", AlloyGuard::Hash("navigation_url_loader")).allowed);
    ASSERT_TRUE(guard->SetParentalPolicy({}));
  }
}

TEST_F(AlloyGuardTest, TogglesAndRetainedCapabilityRecheck) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  for (std::string_view id : {"favicon_loader", "open_search", "alloy_dns_prefetch"}) {
    AlloyGuard::Options off;
    off.favicons = false;
    guard->SetOptions(off);
    EXPECT_FALSE(guard->Decide(guard->Hash(id), "host", "creation").allowed);
    AlloyGuard::Options on;
    on.favicons = on.open_search = on.dns_prefetch = on.preconnect = true;
    guard->SetOptions(on);
    EXPECT_TRUE(guard->Decide(guard->Hash(id), "host", "creation").allowed);
    guard->SetOptions(off);
    EXPECT_FALSE(guard->Decide(guard->Hash(id), "host", "operation",
                               Op::kRequest, guard->Hash(id)).allowed);
  }
  guard->SetOptions({});
  const int rtc = guard->Hash("webrtc_peer_connection");
  EXPECT_TRUE(guard->Decide(rtc, "host:3478", "P2P.Create").allowed);
  EXPECT_TRUE(guard->Decide(rtc, "host", "P2P.GetHostAddress", Op::kRequest, rtc).allowed);
  EXPECT_FALSE(guard->Decide(guard->Hash("blink_resource_loader"), "host",
                            "P2P.CreateSocket", Op::kRequest, rtc).allowed);
  EXPECT_FALSE(guard->Decide(guard->Hash("alloy_dns_prefetch"), "host",
                            "HostResolver.ResolveHost", Op::kStandaloneDns).allowed);
}

TEST_F(AlloyGuardTest, ParentalPolicyOnlyRestrictsBaselineAdmission) {
  using Reason = AlloyGuard::BlockReason;
  auto guard = base::MakeRefCounted<AlloyGuard>();
  const int page = AlloyGuard::Hash("blink_resource_loader");
  const int service = AlloyGuard::Hash("reporting");
  const int search = AlloyGuard::Hash("open_search");
  const auto decide = [&](int hash) {
    return guard->DecideRequest(hash, "https://example.com/", "boundary");
  };

  guard->SetParentalPolicy({AlloyGuard::ClassBit(C::kPageLoad) |
                               AlloyGuard::ClassBit(C::kBrowserService) |
                               AlloyGuard::ClassBit(C::kUnannotated) |
                               AlloyGuard::ClassBit(C::kOnBehalfOfPage),
                           {}});
  EXPECT_FALSE(decide(page).allowed);
  EXPECT_EQ(decide(page).reason, Reason::kParentalPolicyDenied);
  EXPECT_FALSE(decide(service).allowed);
  EXPECT_EQ(decide(service).reason, Reason::kGuardClassDenied);
  EXPECT_FALSE(decide(0).allowed);
  EXPECT_EQ(decide(0).reason, Reason::kUnannotatedDenied);
  EXPECT_FALSE(decide(search).allowed);
  EXPECT_EQ(decide(search).reason, Reason::kTrafficToggleOff);

  guard->SetParentalPolicy({});
  EXPECT_TRUE(decide(page).allowed);
  EXPECT_FALSE(decide(service).allowed);
  EXPECT_FALSE(decide(0).allowed);
}

TEST_F(AlloyGuardTest, ParentalPolicyMatchesHostOrRegistrableDomain) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  ASSERT_TRUE(guard->SetParentalPolicy(
      {0, {"ExAmPlE.Co.Uk.", "only.example.org", "192.0.2.5", "[2001:db8::5]"}}));
  const int page = AlloyGuard::Hash("navigation_url_loader");
  for (const char* endpoint : {"https://example.co.uk/path",
                               "https://a.example.co.uk:8443/path",
                               "foo.example.co.uk:443",
                               "https://only.example.org./",
                               "192.0.2.5:443", "[2001:db8::5]:443"}) {
    SCOPED_TRACE(endpoint);
    const auto decision = guard->DecideRequest(page, endpoint, "boundary");
    EXPECT_FALSE(decision.allowed);
    EXPECT_EQ(decision.reason, AlloyGuard::BlockReason::kParentalPolicyDenied);
  }
  for (const char* endpoint : {"https://notexample.co.uk/",
                               "https://example.co.uk.other.test/",
                               "https://sub.only.example.org/",
                               "https://example.co.uk@other.test/",
                               "https://other.test/?q=example.co.uk"}) {
    SCOPED_TRACE(endpoint);
    EXPECT_TRUE(guard->DecideRequest(page, endpoint, "boundary").allowed);
  }
}

TEST_F(AlloyGuardTest, InvalidHostRulePreservesActivePolicy) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  ASSERT_TRUE(guard->SetParentalPolicy({0, {"example.com"}}));
  EXPECT_FALSE(guard->SetParentalPolicy({0, {"https://other.test/"}}));
  const int page = AlloyGuard::Hash("navigation_url_loader");
  EXPECT_FALSE(guard->DecideRequest(page, "https://example.com/", "boundary")
                   .allowed);
  EXPECT_TRUE(guard->DecideRequest(page, "https://other.test/", "boundary")
                  .allowed);
}

TEST_F(AlloyGuardTest, P2PUdpChecksEverySendDestination) {
  auto guard =
      base::MakeRefCounted<AlloyGuard>(AlloyGuard::RecordingMode::kForbidden);
  ASSERT_TRUE(guard->SetParentalPolicy(
      {0, {"198.51.100.7", "[2001:db8::1]"}}));
  const AlloyCapability capability(guard,
                                   AlloyGuard::Hash("alloy_webrtc_manager"));
  const net::IPEndPoint initial(net::IPAddress::IPv4Localhost(), 3478);
  ASSERT_TRUE(capability.Check(initial.ToString(), "P2PSocketUdp.Init"));
  EXPECT_TRUE(AlloyAllowsP2PUdpSend(capability, initial));

  std::vector<mojom::P2PSendPacketPtr> batch;
  batch.push_back(mojom::P2PSendPacket::New());
  batch.front()->packet_info.destination = initial;
  EXPECT_TRUE(AlloyAllowsP2PUdpSendBatch(capability, batch));

  batch.push_back(mojom::P2PSendPacket::New());
  for (const char* literal : {"198.51.100.7", "2001:db8::1"}) {
    SCOPED_TRACE(literal);
    net::IPAddress address;
    ASSERT_TRUE(address.AssignFromIPLiteral(literal));
    const net::IPEndPoint denied(address, 1234);
    EXPECT_FALSE(AlloyAllowsP2PUdpSend(capability, denied));
    batch.back()->packet_info.destination = denied;
    EXPECT_FALSE(AlloyAllowsP2PUdpSendBatch(capability, batch));
  }
}

TEST_F(AlloyGuardTest, ParentalPolicyRechecksRetainedEffectiveOwner) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  const int rtc = AlloyGuard::Hash("alloy_webrtc_manager");
  const int dns = AlloyGuard::Hash("alloy_native_dns");
  const int download = AlloyGuard::Hash("download_manager_resume");
  const int page = AlloyGuard::Hash("navigation_url_loader");
  AlloyCapability capability(guard, rtc);
  EXPECT_TRUE(capability.Check("peer.test:443", "P2P"));
  guard->SetParentalPolicy({AlloyGuard::ClassBit(C::kWebRtc) |
                               AlloyGuard::ClassBit(C::kPageDownload),
                           {}});
  EXPECT_FALSE(capability.Check("peer.test:443", "P2P"));
  EXPECT_FALSE(guard->Decide(dns, "peer.test", "owned DNS", Op::kOwnedDns, rtc)
                   .allowed);
  EXPECT_FALSE(guard->DecideRequest(download, "https://example.com/", "resume",
                                    page)
                   .allowed);
}

TEST_F(AlloyGuardTest, BlockEventIsAsynchronousAndObserverCanReenterGuard) {
  auto guard =
      base::MakeRefCounted<AlloyGuard>(AlloyGuard::RecordingMode::kForbidden);
  auto consumer = base::MakeRefCounted<base::TestSimpleTaskRunner>();
  std::vector<AlloyGuard::BlockEvent> events;
  guard->SetBlockEventObserver(
      consumer, base::BindLambdaForTesting([&](AlloyGuard::BlockEvent event) {
        guard->SetOptions({});
        events.push_back(std::move(event));
      }));

  const int page = AlloyGuard::Hash("navigation_url_loader");
  ASSERT_TRUE(guard->SetParentalPolicy({0, {"blocked.example"}}));
  EXPECT_TRUE(guard->DecideRequest(page, "https://allowed.example/", "ok")
                  .allowed);
  std::string endpoint = "https://blocked.example/path";
  std::string entry_point = "URLLoaderFactory.CreateLoaderAndStart";
  EXPECT_FALSE(guard->DecideRequest(page, endpoint, entry_point).allowed);
  endpoint.clear();
  entry_point.clear();
  EXPECT_TRUE(events.empty());

  consumer->RunUntilIdle();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].traffic_class, C::kPageLoad);
  EXPECT_EQ(events[0].reason, AlloyGuard::BlockReason::kParentalPolicyDenied);
  EXPECT_EQ(events[0].url_or_host, "https://blocked.example/path");
  EXPECT_EQ(events[0].entry_point, "URLLoaderFactory.CreateLoaderAndStart");
  EXPECT_EQ(events[0].dropped_before, 0u);
}

TEST_F(AlloyGuardTest, StalledObserverDropsNewestAndReportsExactCountOnce) {
  auto guard =
      base::MakeRefCounted<AlloyGuard>(AlloyGuard::RecordingMode::kForbidden);
  auto consumer = base::MakeRefCounted<base::TestSimpleTaskRunner>();
  std::vector<AlloyGuard::BlockEvent> events;
  guard->SetBlockEventObserver(
      consumer, base::BindLambdaForTesting([&](AlloyGuard::BlockEvent event) {
        events.push_back(std::move(event));
      }));
  const int blocked = AlloyGuard::Hash("reporting");
  for (int i = 0; i < 71; ++i) {
    EXPECT_FALSE(
        guard->Decide(blocked, "blocked.example", std::to_string(i)).allowed);
  }
  EXPECT_TRUE(events.empty());
  consumer->RunUntilIdle();
  ASSERT_EQ(events.size(), 64u);
  for (size_t i = 0; i < events.size(); ++i) {
    EXPECT_EQ(events[i].entry_point, std::to_string(i));
    EXPECT_EQ(events[i].dropped_before, i == 0 ? 7u : 0u);
  }
  EXPECT_FALSE(guard->Decide(blocked, "blocked.example", "recovered").allowed);
  consumer->RunUntilIdle();
  ASSERT_EQ(events.size(), 65u);
  EXPECT_EQ(events.back().entry_point, "recovered");
  EXPECT_EQ(events.back().dropped_before, 0u);
}

TEST_F(AlloyGuardTest, ClearingObserverDiscardsPendingEventsAndDrops) {
  auto guard =
      base::MakeRefCounted<AlloyGuard>(AlloyGuard::RecordingMode::kForbidden);
  auto consumer = base::MakeRefCounted<base::TestSimpleTaskRunner>();
  const int blocked = AlloyGuard::Hash("reporting");
  guard->SetBlockEventObserver(
      consumer, base::BindLambdaForTesting([](AlloyGuard::BlockEvent) {
        ADD_FAILURE() << "Cleared observer was called";
      }));
  for (int i = 0; i < 65; ++i)
    EXPECT_FALSE(guard->Decide(blocked, "discard.example", "discard").allowed);
  guard->SetBlockEventObserver(nullptr, {});
  EXPECT_FALSE(guard->Decide(blocked, "unobserved.example", "none").allowed);

  std::vector<AlloyGuard::BlockEvent> replacements;
  guard->SetBlockEventObserver(
      consumer, base::BindLambdaForTesting([&](AlloyGuard::BlockEvent event) {
        replacements.push_back(std::move(event));
      }));
  consumer->RunUntilIdle();
  EXPECT_TRUE(replacements.empty());
  EXPECT_FALSE(guard->Decide(blocked, "fresh.example", "fresh").allowed);
  consumer->RunUntilIdle();
  ASSERT_EQ(replacements.size(), 1u);
  EXPECT_EQ(replacements.front().url_or_host, "fresh.example");
  EXPECT_EQ(replacements.front().dropped_before, 0u);
}

TEST_F(AlloyGuardTest, SharedSourceCountsInFlightDeliveryAcrossContexts) {
  auto first = base::MakeRefCounted<AlloyGuard>(AlloyGuard::RecordingMode::kForbidden);
  auto second = base::MakeRefCounted<AlloyGuard>(AlloyGuard::RecordingMode::kForbidden);
  auto source = base::MakeRefCounted<AlloyGuard::BlockEventSource>();
  first->SetBlockEventSource(source);
  second->SetBlockEventSource(source);
  auto runner = base::MakeRefCounted<base::TestSimpleTaskRunner>();
  std::vector<AlloyGuard::BlockEvent> events;
  base::OnceClosure received;
  source->SetObserver(runner, base::BindLambdaForTesting(
      [&](AlloyGuard::BlockEvent event, base::OnceClosure consumed) {
        EXPECT_FALSE(received);
        events.push_back(std::move(event));
        received = std::move(consumed);
      }));

  const int blocked = AlloyGuard::Hash("reporting");
  EXPECT_FALSE(first->Decide(blocked, "blocked.example", "in-flight").allowed);
  runner->RunUntilIdle();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events.front().dropped_before, 0u);
  for (size_t index = 0; index < 65; ++index) {
    auto& context = index % 2 ? first : second;
    EXPECT_FALSE(context->Decide(blocked, "blocked.example",
                                 std::to_string(index)).allowed);
  }
  runner->RunUntilIdle();
  EXPECT_EQ(events.size(), 1u);
  ASSERT_TRUE(received);
  std::move(received).Run();
  runner->RunUntilIdle();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events.back().dropped_before, 2u);
  EXPECT_EQ(events.back().entry_point, "0");

  source->SetObserver(runner, base::BindLambdaForTesting(
      [&](AlloyGuard::BlockEvent event, base::OnceClosure consumed) {
        events.push_back(std::move(event));
        std::move(consumed).Run();
      }));
  std::move(received).Run();
  EXPECT_FALSE(second->Decide(blocked, "blocked.example", "new-owner").allowed);
  runner->RunUntilIdle();
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events.back().entry_point, "new-owner");
  EXPECT_EQ(events.back().dropped_before, 0u);
}

TEST_F(AlloyGuardTest, RealPreconnectLabelsAndTheirDnsFollowThePreconnectToggle) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  for (auto id : {"predictive_preconnect", "search_engine_preconnect", "network_hints_preconnect"}) {
    SCOPED_TRACE(id);
    const int hash = guard->Hash(id);
    EXPECT_EQ(guard->Classify(hash).annotation_id, id);
    EXPECT_EQ(guard->Classify(hash).traffic_class, C::kOnBehalfOfPage);
    EXPECT_FALSE(guard->Decide(hash, "host", "preconnect", Op::kPreconnect).allowed);
    AlloyGuard::Options options;
    options.preconnect = true;
    guard->SetOptions(options);
    EXPECT_TRUE(guard->Decide(hash, "host", "preconnect", Op::kPreconnect).allowed);
    EXPECT_TRUE(guard->Decide(guard->Hash("alloy_native_dns"), "host", "dns", Op::kOwnedDns, hash).allowed);
    guard->SetOptions({});
    EXPECT_FALSE(guard->Decide(guard->Hash("alloy_native_dns"), "host", "dns", Op::kOwnedDns, hash).allowed);
  }
}

#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
TEST_F(AlloyGuardTest, OneJsonLinePerDenial) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  auto path = dir.GetPath().AppendASCII("alloy-guard.log");
  auto guard = base::MakeRefCounted<AlloyGuard>();
  guard->Configure(base::File(path, base::File::FLAG_CREATE_ALWAYS |
                                   base::File::FLAG_APPEND), {});
  EXPECT_FALSE(guard->Decide(guard->Hash("alloy_guard_canary"),
                            "https://example.com/\"\n", "canary").allowed);
  tasks_.RunUntilIdle();
  std::string text;
  ASSERT_TRUE(base::ReadFileToString(path, &text));
  ASSERT_EQ(text.find('\n'), text.size() - 1);
  auto row = base::JSONReader::ReadDict(text, base::JSON_PARSE_RFC);
  ASSERT_TRUE(row);
  EXPECT_EQ(*row->FindString("annotation_id"), "alloy_guard_canary");
  EXPECT_EQ(*row->FindString("class"), "browser-service");
  EXPECT_EQ(*row->FindString("endpoint"), "https://example.com/\"\n");
}
#else
TEST_F(AlloyGuardTest, ProductDenialRetainsClassWithoutLogWriter) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  auto consumer = base::MakeRefCounted<base::TestSimpleTaskRunner>();
  int deliveries = 0;
  // A denial predating the observer must never be replayed.
  const auto decision = guard->Decide(guard->Hash("alloy_guard_canary"),
                                     "https://example.com/", "product");
  EXPECT_FALSE(decision.allowed);
  EXPECT_EQ(decision.traffic_class, C::kBrowserService);
  EXPECT_EQ(decision.annotation_id, "alloy_guard_canary");
  guard->SetBlockEventObserver(
      consumer, base::BindLambdaForTesting(
                    [&](AlloyGuard::BlockEvent) { ++deliveries; }));
  consumer->RunUntilIdle();
  EXPECT_EQ(deliveries, 0);
  EXPECT_FALSE(guard->Decide(guard->Hash("alloy_guard_canary"),
                             "https://example.com/", "product").allowed);
  consumer->RunUntilIdle();
  EXPECT_EQ(deliveries, 1);
}
#endif

TEST_F(AlloyGuardTest,
       NoRecordingOwnerCannotAcquireAWriterThroughConfiguration) {
  auto guard =
      base::MakeRefCounted<AlloyGuard>(AlloyGuard::RecordingMode::kForbidden);
#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const auto path = dir.GetPath().AppendASCII("unusable-descriptor.log");
  guard->Configure(base::File(path, base::File::FLAG_CREATE_ALWAYS |
                                        base::File::FLAG_APPEND),
                   {});
#endif
  const auto denied =
      guard->Decide(guard->Hash("alloy_guard_canary"),
                    "https://guest.test/private", "memory-owner");
  EXPECT_FALSE(denied.allowed);
  EXPECT_EQ(denied.traffic_class, C::kBrowserService);
  EXPECT_TRUE(guard
                  ->Decide(guard->Hash("blink_resource_loader"),
                           "https://guest.test/page", "page")
                  .allowed);
  tasks_.RunUntilIdle();
#if BUILDFLAG(ALLOY_ENABLE_GUARD_LOG)
  std::string bytes;
  ASSERT_TRUE(base::ReadFileToString(path, &bytes));
  EXPECT_TRUE(bytes.empty());
#endif
}

TEST_F(AlloyGuardTest, ChildCannotLaunderMissingOrUnknownOwner) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  const int page = guard->Hash("blink_resource_loader");
  for (int owner : {0, -1, 123456, guard->Hash("alloy_browser_socket")}) {
    AlloyCapability capability(guard, owner);
    EXPECT_FALSE(capability.Check("host:443", "child", page));
  }
  AlloyCapability rtc(guard, guard->Hash("alloy_webrtc_manager"));
  EXPECT_TRUE(rtc.Check("stun.invalid", "P2P.GetHostAddress"));
  EXPECT_TRUE(rtc.Check("peer:3478", "P2P.CreateSocket", guard->Hash("webrtc_peer_connection")));
  EXPECT_FALSE(rtc.Check("host:443", "child", page));
}

TEST_F(AlloyGuardTest, DownloadContinuationsRequireTheOriginalPageOwner) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  for (auto continuation : {"download_manager_resume", "parallel_download_job"}) {
    const int tag = guard->Hash(continuation);
    EXPECT_FALSE(guard->Decide(tag, "file", "unowned").allowed);
    EXPECT_FALSE(guard->DecideRequest(tag, "file", "unowned").allowed);
    for (auto owner : {"renderer_initiated_download", "navigation_url_loader"}) {
      const auto result = guard->Decide(tag, "file", "continuation",
          Op::kDownloadContinuation, guard->Hash(owner));
      EXPECT_TRUE(result.allowed);
      EXPECT_EQ(result.traffic_class, C::kPageDownload);
      EXPECT_EQ(result.annotation_id, continuation);
      EXPECT_EQ(result.originating_annotation_id, owner);
      const auto boundary = guard->DecideRequest(tag, "file", "boundary",
                                                guard->Hash(owner));
      EXPECT_TRUE(boundary.allowed);
      EXPECT_EQ(boundary.traffic_class, C::kPageDownload);
      EXPECT_EQ(boundary.originating_annotation_id, owner);
    }
    for (int owner : {0, -1, 123456, guard->Hash("missing"),
                     guard->Hash("reporting"), guard->Hash("blink_resource_loader"),
                     guard->Hash("service_worker_script_load"), tag}) {
      EXPECT_FALSE(guard->Decide(tag, "file", "continuation",
          Op::kDownloadContinuation, owner).allowed);
      EXPECT_FALSE(guard->DecideRequest(tag, "file", "boundary", owner).allowed);
    }
  }
  // An inherited page owner is not a general-purpose browser-service exemption.
  EXPECT_FALSE(guard->Decide(guard->Hash("reporting"), "file", "unrelated",
      Op::kDownloadContinuation, guard->Hash("navigation_url_loader")).allowed);
}

TEST_F(AlloyGuardTest, DnsTransportRequiresRealOriginAndRetainsClass) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  for (auto transport : {"alloy_native_dns", "dns_over_https"}) {
    const int hash = guard->Hash(transport);
    EXPECT_FALSE(guard->Decide(hash, "resolver", "native").allowed);
    for (auto owner : {"blink_resource_loader", "webrtc_peer_connection", "alloy_webtransport_page"}) {
      const auto decision = guard->Decide(hash, "resolver", "native", Op::kOwnedDns, guard->Hash(owner));
      EXPECT_TRUE(decision.allowed);
      EXPECT_EQ(decision.annotation_id, transport);
      EXPECT_EQ(decision.originating_annotation_id, owner);
      EXPECT_EQ(decision.traffic_class, guard->Classify(guard->Hash(owner)).traffic_class);
      if (hash == guard->Hash("dns_over_https")) {
        EXPECT_TRUE(guard->DecideRequest(hash, "resolver", "boundary",
                                        guard->Hash(owner)).allowed);
      }
    }
    EXPECT_FALSE(guard->Decide(hash, "resolver", "native", Op::kOwnedDns, -1).allowed);
    EXPECT_FALSE(guard->Decide(hash, "resolver", "native", Op::kOwnedDns, guard->Hash("reporting")).allowed);
    AlloyGuard::Options options;
    options.dns_prefetch = true;
    guard->SetOptions(options);
    EXPECT_FALSE(guard->Decide(hash, "resolver", "probe", Op::kOwnedDns, -1).allowed);
    EXPECT_TRUE(guard->Decide(hash, "resolver", "explicit", Op::kOwnedDns, guard->Hash("alloy_dns_prefetch")).allowed);
    guard->SetOptions({});
  }
  EXPECT_FALSE(guard->Decide(guard->Hash("reporting"), "collector", "native", Op::kOwnedDns,
                            guard->Hash("blink_resource_loader")).allowed);
}

TEST_F(AlloyGuardTest, WorkerLoadsRequireTheValidatedPageCreator) {
  auto guard = base::MakeRefCounted<AlloyGuard>();
  const int worker = guard->Hash("worker_script_load");
  EXPECT_FALSE(guard->DecideRequest(worker, "https://host/worker.js", "unowned").allowed);
  // It is not an annotation-level exemption: extension and browser documents
  // use the same native fetcher and may request an ordinary HTTPS worker URL.
  for (auto scheme : {"https", "http", "file", "data", "about", "custom-page"}) {
    const int owner = net::AlloyWorkerOwnerForPrincipal(scheme, false);
    const auto result = guard->DecideRequest(worker, "https://host/worker.js", "page", owner);
    EXPECT_TRUE(result.allowed);
    EXPECT_EQ(result.annotation_id, "worker_script_load");
    EXPECT_EQ(result.originating_annotation_id, "blink_resource_loader");
    EXPECT_EQ(result.traffic_class, C::kPageLoad);
  }
  for (int owner : {0, -1, 123456, worker, guard->Hash("reporting"),
                   guard->Hash("renderer_initiated_download"),
                   net::AlloyWorkerOwnerForPrincipal("chrome-extension", false),
                   net::AlloyWorkerOwnerForPrincipal("isolated-app", false),
                   net::AlloyWorkerOwnerForPrincipal("https", true),
                   net::AlloyWorkerOwnerForPrincipal("chrome", true),
                   net::AlloyWorkerOwnerForPrincipal("", false)}) {
    EXPECT_FALSE(guard->DecideRequest(worker, "https://host/worker.js", "non-page", owner).allowed);
  }
  const int page = guard->Hash("blink_resource_loader");
  EXPECT_FALSE(guard->DecideRequest(guard->Hash("reporting"), "collector", "service", page).allowed);
  EXPECT_FALSE(guard->Decide(guard->Hash("reporting"), "collector", "forged-operation", Op::kWorkerScript, page).allowed);
}

TEST_F(AlloyGuardTest, WorkerOwnershipStaysInItsTrustedOperation) {
  ResourceRequest::TrustedParams params;
  const int worker = AlloyGuard::Hash("worker_script_load");
  const int page = AlloyGuard::Hash("blink_resource_loader");
  params.alloy_download_owner = page;
  EXPECT_EQ(params.AlloyOriginatingOwner(worker, true), 0);
  params.alloy_worker_owner = page;
  EXPECT_EQ(params.AlloyOriginatingOwner(worker, true), page);
  EXPECT_EQ(params.AlloyOriginatingOwner(worker, false), 0);
  params.alloy_download_owner = 0;
  EXPECT_EQ(params.AlloyOriginatingOwner(AlloyGuard::Hash("reporting"), true), 0);
  ResourceRequest::TrustedParams copied(params);
  EXPECT_EQ(copied.alloy_worker_owner, page);
  EXPECT_TRUE(params.EqualsForTesting(copied));
  copied.alloy_worker_owner = 0;
  EXPECT_FALSE(params.EqualsForTesting(copied));
}
}  // namespace
}  // namespace network
