// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// The address of a refused certificate is the one of the socket that received
// it, and allowing the certificate counts for that address only. Real sockets,
// real TLS and two servers with the same certificate on 127.0.0.1 and 127.0.0.2.
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/files/scoped_file.h"
#include "base/functional/bind.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/raw_ref.h"
#include "base/posix/eintr_wrapper.h"
#include "base/run_loop.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/bind.h"
#include "base/test/scoped_feature_list.h"
#include "base/threading/platform_thread.h"
#include "base/threading/simple_thread.h"
#include "mojo/public/cpp/test_support/test_utils.h"
#include "net/base/features.h"
#include "net/base/io_buffer.h"
#include "net/base/isolation_info.h"
#include "net/base/network_handle.h"
#include "net/base/network_isolation_key.h"
#include "net/cert/mock_cert_verifier.h"
#include "net/dns/mock_host_resolver.h"
#include "net/http/http_network_session.h"
#include "net/http/http_server_properties.h"
#include "net/http/http_transaction_factory.h"
#include "net/log/net_log_entry.h"
#include "net/log/net_log_event_type.h"
#include "net/log/net_log_with_source.h"
#include "net/log/test_net_log.h"
#include "net/proxy_resolution/configured_proxy_resolution_service.h"
#include "net/quic/crypto_test_utils_chromium.h"
#include "net/quic/quic_context.h"
#include "net/quic/quic_session_pool.h"
#include "net/ssl/ssl_config.h"
#include "net/ssl/ssl_info.h"
#include "net/ssl/ssl_server_config.h"
#include "net/storage_access_api/status.h"
#include "net/test/cert_test_util.h"
#include "net/test/embedded_test_server/embedded_test_server.h"
#include "net/test/embedded_test_server/http_request.h"
#include "net/test/embedded_test_server/http_response.h"
#include "net/test/test_data_directory.h"
#include "net/test/test_with_task_environment.h"
#include "net/third_party/quiche/src/quiche/quic/tools/quic_memory_cache_backend.h"
#include "net/tools/quic/quic_simple_server.h"
#include "net/traffic_annotation/network_traffic_annotation_test_helper.h"
#include "net/url_request/url_request.h"
#include "net/url_request/url_request_context.h"
#include "net/url_request/url_request_context_builder.h"
#include "net/websockets/websocket_event_interface.h"
#include "net/websockets/websocket_handshake_request_info.h"
#include "net/websockets/websocket_handshake_response_info.h"
#include "net/websockets/websocket_stream.h"
#include "services/network/public/cpp/ssl_info_mojom_traits.h"
#include "services/network/public/mojom/ssl_info.mojom.h"
#include "testing/gmock/include/gmock/gmock.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"
#include "url/origin.h"

namespace net {
namespace {
using testing::ElementsAre;
using testing::SizeIs;
using Peer = std::optional<IPAddress>;

constexpr char kSite[] = "site.test";
const Peer kFirst = IPAddress(127, 0, 0, 1);
const Peer kSecond = IPAddress(127, 0, 0, 2);
const Peer kUnknown;

// One certificate error as the browser process would learn of it.
struct Refusal {
  Peer peer;
  int error;
  bool resumed;
};

std::vector<Peer> PeersOf(const std::vector<Refusal>& refusals) {
  std::vector<Peer> peers;
  for (const auto& refusal : refusals) {
    peers.push_back(refusal.peer);
  }
  return peers;
}

// Decides after a certificate error: true continues, as an accept does.
using Decide = base::RepeatingCallback<bool(size_t refusals)>;

class Load final : public URLRequest::Delegate {
 public:
  Load(URLRequestContext& context, const GURL& url, Decide decide)
      : decide_(std::move(decide)),
        request_(context.CreateRequest(url, DEFAULT_PRIORITY, this,
                                       TRAFFIC_ANNOTATION_FOR_TESTS,
                                       handles::kInvalidNetworkHandle)) {
    request_->Start();
    done_.Run();
  }
  void OnSSLCertificateError(URLRequest* request,
                             int error,
                             const SSLInfo& info,
                             bool) override {
    refusals.push_back({info.cert_error_peer, error,
                        info.handshake_type == SSLInfo::HANDSHAKE_RESUME});
    if (decide_.Run(refusals.size())) {
      request->ContinueDespiteLastError();
    } else {
      request->CancelWithSSLError(error, info);
    }
  }
  void OnResponseStarted(URLRequest* request, int error) override {
    result = error;
    if (error != OK) {
      done_.Quit();
      return;
    }
    accepted_peer = request->ssl_info().cert_error_peer;
    early_data_accepted = request->ssl_info().early_data_accepted;
    Read();
  }
  void OnReadCompleted(URLRequest*, int bytes) override {
    if (bytes > 0) {
      Read();
    } else {
      done_.Quit();
    }
  }

  std::vector<Refusal> refusals;
  int result = ERR_IO_PENDING;
  Peer accepted_peer;
  bool early_data_accepted = false;

 private:
  void Read() {
    int bytes;
    while ((bytes = request_->Read(buffer_.get(), buffer_->size())) > 0) {
    }
    if (bytes != ERR_IO_PENDING) {
      done_.Quit();
    }
  }
  const Decide decide_;
  base::RunLoop done_;
  const scoped_refptr<IOBufferWithSize> buffer_ =
      base::MakeRefCounted<IOBufferWithSize>(4096);
  const std::unique_ptr<URLRequest> request_;
};

// The server answers the handshake with 404, which proves TLS was accepted.
struct SocketOutcome {
  std::vector<Refusal> refusals;
  std::optional<int> response;
  base::RunLoop done;
};
class SocketDelegate final : public WebSocketStream::ConnectDelegate {
 public:
  SocketDelegate(SocketOutcome& outcome, Decide decide)
      : outcome_(outcome), decide_(std::move(decide)) {}
  void OnCreateRequest(URLRequest*) override {}
  int OnURLRequestConnected(URLRequest*,
                            const TransportInfo&,
                            CompletionOnceCallback) override {
    return OK;
  }
  void OnSuccess(std::unique_ptr<WebSocketStream>,
                 std::unique_ptr<WebSocketHandshakeResponseInfo>) override {
    ADD_FAILURE() << "the fixture never upgrades";
    outcome_->done.Quit();
  }
  void OnFailure(const std::string&, int, std::optional<int> response) override {
    outcome_->response = response;
    outcome_->done.Quit();
  }
  void OnStartOpeningHandshake(
      std::unique_ptr<WebSocketHandshakeRequestInfo>) override {}
  void OnSSLCertificateError(
      std::unique_ptr<WebSocketEventInterface::SSLErrorCallbacks> callbacks,
      int error,
      const SSLInfo& info,
      bool) override {
    outcome_->refusals.push_back(
        {info.cert_error_peer, error,
         info.handshake_type == SSLInfo::HANDSHAKE_RESUME});
    if (decide_.Run(outcome_->refusals.size())) {
      callbacks->ContinueSSLRequest();
    } else {
      callbacks->CancelSSLRequest(error, &info);
    }
  }
  int OnAuthRequired(const AuthChallengeInfo&,
                     scoped_refptr<HttpResponseHeaders>,
                     const IPEndPoint&,
                     base::OnceCallback<void(const AuthCredentials*)>,
                     std::optional<AuthCredentials>*) override {
    return ERR_UNEXPECTED;
  }

 private:
  const raw_ref<SocketOutcome> outcome_;
  const Decide decide_;
};

// Forwards every SOCKS5 connection to one port on 127.0.0.1, whatever name was
// asked for: the browser cannot know which address the proxy chose.
class SocksProxy final : public base::DelegateSimpleThread::Delegate {
 public:
  explicit SocksProxy(uint16_t destination) : destination_(destination) {
    listener_.reset(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    PCHECK(pipe2(stop_, O_CLOEXEC) == 0);
    sockaddr_in address = Loopback(0);
    socklen_t size = sizeof(address);
    PCHECK(bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), size) == 0);
    PCHECK(listen(listener_.get(), 8) == 0);
    PCHECK(getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&address),
                       &size) == 0);
    port_ = ntohs(address.sin_port);
    thread_.Start();
  }
  ~SocksProxy() override {
    PCHECK(HANDLE_EINTR(write(stop_[1], "x", 1)) == 1);
    thread_.Join();
    close(stop_[0]);
    close(stop_[1]);
  }
  uint16_t port() const { return port_; }
  int connections() const { return connections_; }

 private:
  static sockaddr_in Loopback(uint16_t port) {
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
  }
  bool Wait(int fd) {
    pollfd ready[] = {{fd, POLLIN, 0}, {stop_[0], POLLIN, 0}};
    return HANDLE_EINTR(poll(ready, 2, -1)) > 0 && !ready[1].revents;
  }
  bool ReadExactly(int fd, unsigned char* out, size_t size) {
    while (size) {
      if (!Wait(fd)) {
        return false;
      }
      const ssize_t count = HANDLE_EINTR(read(fd, out, size));
      if (count <= 0) {
        return false;
      }
      out += count;
      size -= count;
    }
    return true;
  }
  void Serve(int client) {
    unsigned char bytes[512];
    if (!ReadExactly(client, bytes, 2) || !ReadExactly(client, bytes, bytes[1]) ||
        HANDLE_EINTR(write(client, "\x05\x00", 2)) != 2 ||
        !ReadExactly(client, bytes, 5) || bytes[3] != 3 ||
        !ReadExactly(client, bytes + 5, bytes[4] + 2u)) {
      return;
    }
    base::ScopedFD server(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in address = Loopback(destination_);
    if (HANDLE_EINTR(connect(server.get(), reinterpret_cast<sockaddr*>(&address),
                             sizeof(address))) != 0 ||
        HANDLE_EINTR(write(client, "\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00",
                           10)) != 10) {
      return;
    }
    ++connections_;
    while (true) {
      pollfd ready[] = {{client, POLLIN, 0},
                        {server.get(), POLLIN, 0},
                        {stop_[0], POLLIN, 0}};
      if (HANDLE_EINTR(poll(ready, 3, -1)) <= 0 || ready[2].revents) {
        return;
      }
      for (int from : {0, 1}) {
        if (!ready[from].revents) {
          continue;
        }
        const ssize_t count =
            HANDLE_EINTR(read(ready[from].fd, bytes, sizeof(bytes)));
        if (count <= 0 ||
            HANDLE_EINTR(write(ready[1 - from].fd, bytes, count)) != count) {
          return;
        }
      }
    }
  }
  // One connection after another is enough: a refused one is closed first.
  void Run() override {
    while (Wait(listener_.get())) {
      base::ScopedFD client(
          HANDLE_EINTR(accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC)));
      if (client.is_valid()) {
        Serve(client.get());
      }
    }
  }
  const uint16_t destination_;
  base::ScopedFD listener_;
  int stop_[2];
  uint16_t port_ = 0;
  std::atomic<int> connections_ = 0;
  base::DelegateSimpleThread thread_{this, "socks"};
};

class CertificateAddressTest : public testing::TestWithParam<bool>,
                               public WithTaskEnvironment {
 protected:
  CertificateAddressTest() {
    // The parameter selects HttpStreamPool, Chromium's other connection path.
    features_.InitWithFeatureState(features::kHappyEyeballsV3, GetParam());
  }

  void StartServers(const SSLServerConfig& config = SSLServerConfig()) {
    for (auto* server : {&first_, &second_}) {
      server->SetSSLConfig(EmbeddedTestServer::CERT_OK, config);
      server->RegisterRequestHandler(base::BindRepeating(
          &CertificateAddressTest::Answer, base::Unretained(this),
          server == &first_ ? "first" : "second"));
    }
    ASSERT_TRUE(first_.Start());
    // The same port, so that only the address tells the two servers apart.
    ASSERT_TRUE(second_.Start(first_.port(), "127.0.0.2"));
  }

  void BuildContext(const std::string& proxy = {}) {
    auto builder = CreateBuilder();
    if (proxy.empty()) {
      builder->set_proxy_resolution_service(
          ConfiguredProxyResolutionService::CreateDirect());
    } else {
      builder->set_proxy_resolution_service(
          ConfiguredProxyResolutionService::CreateFixedForTest(
              proxy, TRAFFIC_ANNOTATION_FOR_TESTS));
    }
    context_ = builder->Build();
  }

  std::unique_ptr<URLRequestContextBuilder> CreateBuilder() {
    auto resolver = std::make_unique<MockHostResolver>();
    resolver_ = resolver.get();
    ResolveTo("127.0.0.1");
    auto verifier = std::make_unique<MockCertVerifier>();
    verifier->set_default_result(ERR_CERT_AUTHORITY_INVALID);
    HttpNetworkSessionParams params;
    params.enable_early_data = true;
    params.enable_quic = false;
    auto builder = std::make_unique<URLRequestContextBuilder>();
    builder->set_host_resolver(std::move(resolver));
    builder->SetCertVerifier(std::move(verifier));
    builder->set_http_network_session_params(params);
    builder->DisableHttpCache();
    return builder;
  }

  void ResolveTo(const std::string& address) {
    resolver_->rules()->ClearRules();
    resolver_->rules()->AddRule(kSite, address);
  }

  GURL Url(const char* scheme = "https") const {
    return GURL(base::StrCat({scheme, "://", kSite, ":",
                              base::NumberToString(first_.port()), "/"}));
  }

  std::unique_ptr<test_server::HttpResponse> Answer(
      const char* name,
      const test_server::HttpRequest& request) {
    (name == std::string_view("first") ? first_requests_ : second_requests_)++;
    auto response = std::make_unique<test_server::BasicHttpResponse>();
    response->AddCustomHeader("Connection", "close");
    response->set_code(request.headers.contains("Upgrade") ? HTTP_NOT_FOUND
                                                           : HTTP_OK);
    response->set_content(name);
    return response;
  }

  // Accepts the first certificate error after sending the site to the second
  // address, and the next one after sending it back.
  Decide MoveAwayAndBack() {
    return base::BindLambdaForTesting([this](size_t refusals) {
      ResolveTo(refusals == 1 ? "127.0.0.2" : "127.0.0.1");
      return refusals <= 2;
    });
  }
  static Decide Accept() {
    return base::BindRepeating([](size_t) { return true; });
  }
  static Decide AcceptOnce() {
    return base::BindRepeating([](size_t refusals) { return refusals == 1; });
  }

  base::test::ScopedFeatureList features_;
  std::atomic<int> first_requests_ = 0;
  std::atomic<int> second_requests_ = 0;
  EmbeddedTestServer first_{EmbeddedTestServer::TYPE_HTTPS};
  EmbeddedTestServer second_{EmbeddedTestServer::TYPE_HTTPS};
  std::unique_ptr<URLRequestContext> context_;
  raw_ptr<MockHostResolver, DisableDanglingPtrDetection> resolver_ = nullptr;
};

TEST_P(CertificateAddressTest, ErrorNamesTheAddressAndSuccessDoesNot) {
  StartServers();
  BuildContext();
  Load load(*context_, Url(), Accept());
  EXPECT_THAT(PeersOf(load.refusals), ElementsAre(kFirst));
  EXPECT_EQ(ERR_CERT_AUTHORITY_INVALID, load.refusals[0].error);
  EXPECT_EQ(OK, load.result);
  EXPECT_EQ(kUnknown, load.accepted_peer);
  EXPECT_EQ(1, first_requests_);
}

TEST_P(CertificateAddressTest, RefusedRequestNeverReachesTheServer) {
  StartServers();
  BuildContext();
  Load load(*context_, Url(),
            base::BindRepeating([](size_t) { return false; }));
  EXPECT_THAT(PeersOf(load.refusals), ElementsAre(kFirst));
  EXPECT_EQ(ERR_CERT_AUTHORITY_INVALID, load.result);
  EXPECT_EQ(0, first_requests_);
}

TEST_P(CertificateAddressTest, AcceptCountsForItsAddressOnly) {
  StartServers();
  BuildContext();
  Load load(*context_, Url(), MoveAwayAndBack());
  EXPECT_THAT(PeersOf(load.refusals), ElementsAre(kFirst, kSecond));
  EXPECT_EQ(OK, load.result);
  EXPECT_EQ(1, first_requests_);
  EXPECT_EQ(0, second_requests_);
}

TEST_P(CertificateAddressTest, NewAddressIsNotReachedWithoutAnAccept) {
  StartServers();
  BuildContext();
  Load load(*context_, Url(), base::BindLambdaForTesting([&](size_t refusals) {
              ResolveTo("127.0.0.2");
              return refusals == 1;
            }));
  EXPECT_THAT(PeersOf(load.refusals), ElementsAre(kFirst, kSecond));
  EXPECT_EQ(ERR_CERT_AUTHORITY_INVALID, load.result);
  EXPECT_EQ(0, first_requests_);
  EXPECT_EQ(0, second_requests_);
}

TEST_P(CertificateAddressTest, MappedAddressIsReportedAsIPv4) {
  StartServers();
  BuildContext();
  ResolveTo("::ffff:127.0.0.1");
  Load load(*context_, Url(), Accept());
  EXPECT_THAT(PeersOf(load.refusals), ElementsAre(kFirst));
  EXPECT_EQ(OK, load.result);
}

TEST_P(CertificateAddressTest, WebSocketIsBoundToTheAddress) {
  StartServers();
  BuildContext();
  SocketOutcome outcome;
  const auto origin = url::Origin::Create(Url());
  auto request = WebSocketStream::CreateAndConnectStream(
      Url("wss"), {}, origin, StorageAccessApiStatus::kNone,
      IsolationInfo::Create(IsolationInfo::RequestType::kOther, origin, origin,
                            SiteForCookies::FromOrigin(origin)),
      HttpRequestHeaders(), context_.get(), NetLogWithSource(),
      WebSocketPriorityHint::kDefault, TRAFFIC_ANNOTATION_FOR_TESTS,
      std::make_unique<SocketDelegate>(outcome, MoveAwayAndBack()),
      handles::kInvalidNetworkHandle);
  outcome.done.Run();
  EXPECT_THAT(PeersOf(outcome.refusals), ElementsAre(kFirst, kSecond));
  EXPECT_EQ(std::optional<int>(HTTP_NOT_FOUND), outcome.response);
  EXPECT_EQ(1, first_requests_);
  EXPECT_EQ(0, second_requests_);
}

// A resumed session has no new certificate message. It must not skip the check.
TEST_P(CertificateAddressTest, ResumedSessionIsChecked) {
  // TLS 1.2 tells at the time of the error that the session was resumed.
  SSLServerConfig config;
  config.version_max = SSL_PROTOCOL_VERSION_TLS1_2;
  StartServers(config);
  BuildContext();
  Load first(*context_, Url(), Accept());
  ASSERT_EQ(OK, first.result);
  Load again(*context_, Url(), Accept());
  ASSERT_THAT(again.refusals, SizeIs(1));
  EXPECT_FALSE(first.refusals[0].resumed);
  EXPECT_TRUE(again.refusals[0].resumed);
  EXPECT_EQ(kFirst, again.refusals[0].peer);
  EXPECT_EQ(OK, again.result);
}

// With early data the request could leave before the handshake is over.
TEST_P(CertificateAddressTest, EarlyDataWaitsForTheCheck) {
  SSLServerConfig config;
  config.early_data_enabled = true;
  StartServers(config);
  BuildContext();
  Load first(*context_, Url(), Accept());
  ASSERT_EQ(OK, first.result);
  Load again(*context_, Url(), Accept());
  EXPECT_THAT(PeersOf(again.refusals), ElementsAre(kFirst));
  EXPECT_EQ(OK, again.result);
  EXPECT_TRUE(again.early_data_accepted);
  ASSERT_EQ(2, first_requests_);

  Load refused(*context_, Url(),
               base::BindRepeating([](size_t) { return false; }));
  EXPECT_THAT(PeersOf(refused.refusals), ElementsAre(kFirst));
  EXPECT_EQ(2, first_requests_);

  Load moved(*context_, Url(), MoveAwayAndBack());
  EXPECT_THAT(PeersOf(moved.refusals), ElementsAre(kFirst, kSecond));
  EXPECT_EQ(OK, moved.result);
  EXPECT_EQ(3, first_requests_);
  EXPECT_EQ(0, second_requests_);
}

TEST_P(CertificateAddressTest, HttpProxyHidesTheAddress) {
  StartServers();
  EmbeddedTestServer proxy;
  const HostPortPair destination(kSite, first_.port());
  proxy.EnableConnectProxy(base::span_from_ref(destination));
  ASSERT_TRUE(proxy.Start());
  BuildContext("http://" + proxy.host_port_pair().ToString());
  Load load(*context_, Url(), AcceptOnce());
  EXPECT_THAT(PeersOf(load.refusals), ElementsAre(kUnknown));
  EXPECT_EQ(OK, load.result);
  EXPECT_EQ(1, first_requests_);
}

TEST_P(CertificateAddressTest, SocksProxyHidesTheAddress) {
  StartServers();
  SocksProxy proxy(first_.port());
  BuildContext("socks5://127.0.0.1:" + base::NumberToString(proxy.port()));
  Load load(*context_, Url(), AcceptOnce());
  EXPECT_THAT(PeersOf(load.refusals), ElementsAre(kUnknown));
  EXPECT_EQ(OK, load.result);
  EXPECT_EQ(1, first_requests_);
  EXPECT_EQ(2, proxy.connections());
}

// A refused certificate over HTTP/3 fails without a question. The connection
// over TCP then raises the error, with the address of its own socket.
TEST_P(CertificateAddressTest, Http3FallsBackToAQuestionOverTcp) {
  StartServers();
  quic::QuicMemoryCacheBackend responses;
  responses.AddSimpleResponse(kSite, "/", 200, "quic");
  const auto version = DefaultSupportedQuicVersions().front();
  QuicSimpleServer quic_server(
      test::ProofSourceForTestingChromium(), quic::QuicConfig(),
      quic::QuicCryptoServerConfig::ConfigOptions(),
      quic::ParsedQuicVersionVector{version}, &responses);
  ASSERT_TRUE(quic_server.Listen(IPEndPoint(IPAddress::IPv4Localhost(), 0)));
  auto builder = CreateBuilder();
  HttpNetworkSessionParams params;
  params.enable_quic = true;
  params.enable_user_alternate_protocol_ports = true;
  builder->set_http_network_session_params(params);
  builder->set_proxy_resolution_service(
      ConfiguredProxyResolutionService::CreateDirect());
  RecordingNetLogObserver log;
  context_ = builder->Build();
  context_->http_server_properties()->SetQuicAlternativeService(
      url::SchemeHostPort(Url()), NetworkAnonymizationKey(),
      AlternativeService(NextProto::kProtoQUIC, kSite,
                         quic_server.server_address().port()),
      base::Time::Now() + base::Days(1), {version});
  // TCP waits for HTTP/3 where that worked before.
  context_->http_transaction_factory()
      ->GetSession()
      ->quic_session_pool()
      ->set_has_quic_ever_worked_on_current_network(true);
  {
    Load load(*context_, Url(), Accept());
    EXPECT_THAT(PeersOf(load.refusals), ElementsAre(kFirst));
    EXPECT_EQ(OK, load.result);
    EXPECT_EQ(1, first_requests_);
  }
  // The fallback proves nothing unless HTTP/3 refused the certificate first.
  const auto entries = log.GetEntries();
  const auto refused = std::ranges::find_if(entries, [](const auto& entry) {
    const std::string* details = entry.params.FindString("details");
    return entry.type == NetLogEventType::QUIC_SESSION_CLOSED && details &&
           details->contains("certificate unknown");
  });
  const auto over_tcp = std::ranges::find(entries, NetLogEventType::SSL_CONNECT,
                                          &NetLogEntry::type);
  ASSERT_TRUE(refused != entries.end());
  ASSERT_TRUE(over_tcp != entries.end());
  EXPECT_LT(refused - entries.begin(), over_tcp - entries.begin());
  context_.reset();
  quic_server.Shutdown();
  base::RunLoop().RunUntilIdle();
}

INSTANTIATE_TEST_SUITE_P(,
                         CertificateAddressTest,
                         testing::Bool(),
                         [](const auto& info) {
                           return info.param ? "StreamPool" : "SocketPool";
                         });

TEST(CertificateAddressConfigTest, AllowedCertificateNeedsTheSameAddress) {
  auto cert = ImportCertFromFile(GetTestCertsDirectory(), "ok_cert.pem");
  auto other = ImportCertFromFile(GetTestCertsDirectory(), "expired_cert.pem");
  ASSERT_TRUE(cert && other);
  SSLConfig config;
  config.allowed_bad_certs.emplace_back(cert, CERT_STATUS_AUTHORITY_INVALID,
                                        kFirst);
  CertStatus status = 0;
  EXPECT_TRUE(config.IsAllowedBadCert(cert.get(), kFirst, &status));
  EXPECT_EQ(CERT_STATUS_AUTHORITY_INVALID, status);
  EXPECT_FALSE(config.IsAllowedBadCert(cert.get(), kSecond, &status));
  EXPECT_FALSE(config.IsAllowedBadCert(cert.get(), kUnknown, &status));
  EXPECT_FALSE(config.IsAllowedBadCert(other.get(), kFirst, &status));

  SSLConfig unknown;
  unknown.allowed_bad_certs.emplace_back(cert, CERT_STATUS_AUTHORITY_INVALID);
  EXPECT_TRUE(unknown.IsAllowedBadCert(cert.get(), kUnknown, nullptr));
  EXPECT_FALSE(unknown.IsAllowedBadCert(cert.get(), kFirst, nullptr));
}

TEST(CertificateAddressMojoTest, AddressCrossesTheProcessBoundary) {
  for (const Peer& peer :
       {kUnknown, kFirst, Peer(IPAddress::IPv6Localhost())}) {
    SSLInfo in, out;
    in.cert_error_peer = peer;
    ASSERT_TRUE(
        mojo::test::SerializeAndDeserialize<network::mojom::SSLInfo>(in, out));
    EXPECT_EQ(peer, out.cert_error_peer);
  }
}
}  // namespace
}  // namespace net
