/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/lease/control_plane.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "modules/multipath/lease_client.h"
#include "modules/multipath/path_pool.h"
#include "nearo/lease/config.h"
#include "nearo/lease/http_server.h"
#include "nearo/lease/lease_store.h"
#include "nearo/lease/relay.h"
#include "nearo/lease/token_auth.h"
#include "rtc_base/logging.h"
#include "rtc_base/task_queue_for_test.h"
#include "test/create_test_field_trials.h"
#include "test/gmock.h"
#include "test/gtest.h"
#include "json/json.h"

namespace webrtc {
namespace nearo {
namespace {

constexpr const char* kToken = "test-token-0123456789abcdef";

std::string AuthorizationHeader(const std::string& token) {
  return "Bearer " + token;
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// A free localhost port for one test run.
int FreePort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = 0;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)),
            0);
  socklen_t len = sizeof(address);
  EXPECT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &len), 0);
  const int port = ntohs(address.sin_port);
  ::close(fd);
  return port;
}

// A blocking loopback HTTP call against a server that runs on its own
// thread (`ThreadedServer` below).
HttpServer::Response HttpCall(int port,
                              const std::string& method,
                              const std::string& target,
                              const std::string& body,
                              const std::string& authorization = "") {
  HttpServer::Response response;
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&address),
                      sizeof(address)),
            0);
  const int flags = ::fcntl(fd, F_GETFL, 0);
  ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  std::string request = method + " " + target + " HTTP/1.1\r\nHost: x\r\n";
  request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  if (!authorization.empty()) {
    request += "Authorization: " + authorization + "\r\n";
  }
  request += "Connection: close\r\n\r\n" + body;
  size_t sent = 0;
  std::string raw;
  const int64_t deadline_ms = NowMs() + 5000;
  while (NowMs() < deadline_ms) {
    if (sent < request.size()) {
      const std::string remaining = request.substr(sent);
      const ssize_t n =
          ::send(fd, remaining.data(), remaining.size(), MSG_DONTWAIT);
      if (n > 0) {
        sent += static_cast<size_t>(n);
      }
    } else {
      char buffer[4096];
      const ssize_t n = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
      if (n > 0) {
        raw.append(buffer, static_cast<size_t>(n));
      }
      const size_t head_end = raw.find("\r\n\r\n");
      if (head_end != std::string::npos) {
        size_t content_length = raw.size();
        const size_t cl = raw.find("Content-Length: ");
        if (cl != std::string::npos) {
          content_length = head_end + 4 + static_cast<size_t>(
              std::atoi(raw.substr(cl + 16).c_str()));
        }
        if (raw.size() >= content_length) {
          break;
        }
      }
    }
    ::usleep(1000);
  }
  ::close(fd);
  const size_t head_end = raw.find("\r\n\r\n");
  if (head_end == std::string::npos) {
    response.status = 0;
    return response;
  }
  const std::string head = raw.substr(0, head_end);
  if (head.rfind("HTTP/1.1 ", 0) == 0) {
    const size_t sp = head.find(' ');
    const std::string digits = head.substr(sp + 1, 3);
    response.status = std::atoi(digits.c_str());
  }
  response.body = raw.substr(head_end + 4);
  return response;
}

// The server on its own thread: the poll loop the deployed main() runs.
class ThreadedServer {
 public:
  explicit ThreadedServer(HttpServer::Handler handler) {
    server_ = std::make_unique<HttpServer>(std::move(handler));
  }

  bool Start(int port) {
    std::string error;
    if (!server_->Start("127.0.0.1", port, &error)) {
      return false;
    }
    thread_ = std::thread([this] { Loop(); });
    return true;
  }

  void Stop() {
    stop_ = true;
    if (thread_.joinable()) {
      thread_.join();
    }
    server_->Stop();
    server_.reset();
  }

 private:
  void Loop() {
    while (!stop_) {
      std::vector<pollfd> fds = server_->fds();
      ::poll(fds.data(), static_cast<nfds_t>(fds.size()), 20);
      const int64_t now_ms = NowMs();
      for (const pollfd& event : fds) {
        if (event.revents != 0) {
          server_->OnPollEvent(event, now_ms);
        }
      }
      server_->CloseIdle(now_ms);
    }
  }

  std::unique_ptr<HttpServer> server_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
};

TokenAuth TokenOf(const char* token) {
  // FromFile needs a file; the tests set the token directly.
  TokenAuth auth;
  auth.SetForTest(token);
  return auth;
}

class LeaseStoreTest : public ::testing::Test {
 protected:
  LeaseStoreTest()
      : store_([&] {
          LeaseStore::Config config;
          config.relay_port_min = 40000;
          config.relay_port_max = 40005;
          config.path_quota_kbps = 8000;
          config.lease_ttl_ms = 5000;
          return config;
        }()) {}

  LeaseStore store_;
};

TEST_F(LeaseStoreTest, AllocatesLeastFreePortsAndPairsTheRoles) {
  LeaseStore::Lease lease;
  ASSERT_EQ(store_.RequestLease("s1", "controlled", 4, "", NowMs(), &lease),
            LeaseStore::CallResult::kOk);
  EXPECT_EQ(lease.paths.size(), 4u);
  EXPECT_EQ(lease.paths[0].path_id, "relay-40000");
  EXPECT_EQ(lease.paths[0].endpoint, "127.0.0.1:40000");
  EXPECT_EQ(lease.paths[0].quota_kbps, 8000);
  EXPECT_GT(lease.paths[0].ttl_ms, 0);
  EXPECT_EQ(lease.total_quota_kbps, 32000);

  // The other role of the same session gets the same paths under the same
  // lease id, so the candidate lists of the two ends match.
  LeaseStore::Lease controller_lease;
  ASSERT_EQ(
      store_.RequestLease("s1", "controller", 4, "", NowMs(),
                          &controller_lease),
      LeaseStore::CallResult::kOk);
  EXPECT_EQ(controller_lease.lease_id, lease.lease_id);
  ASSERT_EQ(controller_lease.paths.size(), lease.paths.size());
  for (size_t i = 0; i < lease.paths.size(); ++i) {
    EXPECT_EQ(controller_lease.paths[i].path_id, lease.paths[i].path_id);
    EXPECT_EQ(controller_lease.paths[i].endpoint, lease.paths[i].endpoint);
  }
}

TEST_F(LeaseStoreTest, APathBelongsToExactlyOneSession) {
  LeaseStore::Lease lease;
  ASSERT_EQ(store_.RequestLease("s1", "controlled", 6, "", NowMs(), &lease),
            LeaseStore::CallResult::kOk);
  // All six ports of the test range are taken; the next session gets
  // nothing.
  LeaseStore::Lease second;
  EXPECT_EQ(store_.RequestLease("s2", "controlled", 2, "", NowMs(), &second),
            LeaseStore::CallResult::kAtCapacity);
  const LeaseStore::Stats stats = store_.GetStats();
  EXPECT_EQ(stats.paths_allocated, 6);
  EXPECT_EQ(stats.paths_total, 6);
  EXPECT_EQ(stats.sessions, 1);
}

TEST_F(LeaseStoreTest, ReleaseFreesThePortsForTheNextSession) {
  LeaseStore::Lease lease;
  ASSERT_EQ(store_.RequestLease("s1", "controlled", 6, "", NowMs(), &lease),
            LeaseStore::CallResult::kOk);
  EXPECT_TRUE(store_.ReleaseLease(lease.lease_id));
  LeaseStore::Lease second;
  ASSERT_EQ(store_.RequestLease("s2", "controlled", 6, "", NowMs(), &second),
            LeaseStore::CallResult::kOk);
  EXPECT_NE(second.lease_id, lease.lease_id);
  // Idempotent teardown: the swept lease releases cleanly again.
  EXPECT_FALSE(store_.ReleaseLease(lease.lease_id));
  EXPECT_TRUE(store_.ReleaseLease(second.lease_id));
}

TEST_F(LeaseStoreTest, RenewExtendsTheLeaseAndUnknownIsNotFound) {
  LeaseStore::Lease lease;
  ASSERT_EQ(store_.RequestLease("s1", "controlled", 2, "", NowMs(), &lease),
            LeaseStore::CallResult::kOk);
  LeaseStore::Lease renewed;
  ASSERT_EQ(store_.RenewLease(lease.lease_id, NowMs() + 3000, &renewed),
            LeaseStore::CallResult::kOk);
  EXPECT_EQ(renewed.lease_id, lease.lease_id);
  EXPECT_EQ(renewed.paths.size(), 2u);
  LeaseStore::Lease missing;
  EXPECT_EQ(store_.RenewLease("lease-nope", NowMs(), &missing),
            LeaseStore::CallResult::kNotFound);
}

TEST_F(LeaseStoreTest, SweepExpiredFreesThePaths) {
  LeaseStore::Lease lease;
  ASSERT_EQ(store_.RequestLease("s1", "controlled", 6, "", NowMs(), &lease),
            LeaseStore::CallResult::kOk);
  store_.SweepExpired(NowMs() + 6000);
  EXPECT_FALSE(store_.HasLease(lease.lease_id));
  LeaseStore::Lease second;
  ASSERT_EQ(store_.RequestLease("s2", "controlled", 6, "", NowMs(), &second),
            LeaseStore::CallResult::kOk);
}

TEST_F(LeaseStoreTest, UsageAccumulatesPerPathAndDiesWithTheLease) {
  LeaseStore::Lease lease;
  ASSERT_EQ(store_.RequestLease("s1", "controlled", 2, "", NowMs(), &lease),
            LeaseStore::CallResult::kOk);
  std::vector<LeaseStore::UsagePath> usage(1);
  usage[0].path_id = "relay-40000";
  usage[0].tx_bytes = 1000;
  usage[0].rx_bytes = 900;
  usage[0].lost_packets = 5;
  usage[0].expected_packets = 50;
  usage[0].evicted_reason = "loss_diverged";
  EXPECT_TRUE(store_.ReportUsage(lease.lease_id, usage, NowMs()));
  usage[0].tx_bytes = 500;
  EXPECT_TRUE(store_.ReportUsage(lease.lease_id, usage, NowMs()));
  const LeaseStore::Stats stats = store_.GetStats();
  ASSERT_EQ(stats.paths.size(), 6u);
  EXPECT_EQ(stats.paths[0].tx_bytes, 1500u);
  EXPECT_EQ(stats.paths[0].rx_bytes, 1800u);
  EXPECT_EQ(stats.paths[0].lost_packets, 10u);
  EXPECT_EQ(stats.paths[0].expected_packets, 100u);
  EXPECT_EQ(stats.paths[0].last_evicted_reason, "loss_diverged");
  EXPECT_TRUE(store_.ReleaseLease(lease.lease_id));
  // The lease is gone: the same report is a 404 on the wire.
  usage[0].tx_bytes = 1;
  EXPECT_FALSE(store_.ReportUsage(lease.lease_id, usage, NowMs()));
}

TEST_F(LeaseStoreTest, CountersTrackTheLeaseLifecycle) {
  const auto stats_of = [this] { return store_.GetStats(); };
  EXPECT_EQ(stats_of().leases_granted, 0);
  EXPECT_EQ(stats_of().lease_requests_ok, 0);

  // One session, both roles asking: one grant, two answered requests.
  LeaseStore::Lease lease;
  ASSERT_EQ(store_.RequestLease("s1", "controlled", 2, "", 1000, &lease),
            LeaseStore::CallResult::kOk);
  ASSERT_EQ(store_.RequestLease("s1", "controller", 2, "", 1001, &lease),
            LeaseStore::CallResult::kOk);
  EXPECT_EQ(stats_of().leases_granted, 1);
  EXPECT_EQ(stats_of().lease_requests_ok, 2);
  EXPECT_EQ(stats_of().leases_released, 0);

  // A renewal and a usage window each count once.
  EXPECT_EQ(store_.RenewLease(lease.lease_id, 2000, &lease),
            LeaseStore::CallResult::kOk);
  EXPECT_EQ(stats_of().renewals_ok, 1);
  EXPECT_EQ(store_.ReportUsage(lease.lease_id, {}, 2100), true);
  EXPECT_EQ(stats_of().usage_reports_ok, 1);

  // An explicit release counts once; a second one is idempotent silence.
  EXPECT_TRUE(store_.ReleaseLease(lease.lease_id));
  EXPECT_FALSE(store_.ReleaseLease(lease.lease_id));
  EXPECT_EQ(stats_of().leases_released, 1);

  // A lease nobody releases ends in the expiry counter.
  ASSERT_EQ(store_.RequestLease("s2", "controlled", 2, "", 3000, &lease),
            LeaseStore::CallResult::kOk);
  store_.SweepExpired(3000 + 6000);
  EXPECT_EQ(stats_of().leases_expired, 1);
  EXPECT_EQ(stats_of().leases_released, 1);
}

TEST_F(LeaseStoreTest, BadRequestsAndCapacity) {
  LeaseStore::Lease lease;
  EXPECT_EQ(store_.RequestLease("", "controlled", 2, "", NowMs(), &lease),
            LeaseStore::CallResult::kBadRequest);
  EXPECT_EQ(store_.RequestLease("s", "bogus", 2, "", NowMs(), &lease),
            LeaseStore::CallResult::kBadRequest);
}

TEST(TokenAuthTest, RejectsMissingWrongAndAcceptsRight) {
  const TokenAuth auth = TokenOf(kToken);
  EXPECT_FALSE(auth.Authorize(""));
  EXPECT_FALSE(auth.Authorize("Bearer "));
  EXPECT_FALSE(auth.Authorize("Bearer wrong-token"));
  EXPECT_FALSE(auth.Authorize("Basic " + std::string(kToken)));
  EXPECT_FALSE(auth.Authorize(AuthorizationHeader(kToken) + "x"));
  EXPECT_TRUE(auth.Authorize(AuthorizationHeader(kToken)));
}

TEST(TokenAuthTest, RejectsEmptyToken) {
  const TokenAuth auth = TokenOf("");
  EXPECT_FALSE(auth.loaded());
  EXPECT_FALSE(auth.Authorize(AuthorizationHeader("anything")));
}

// The control plane over a real loopback HTTP server.
class ControlPlaneHttpTest : public ::testing::Test {
 protected:
  void SetUp() override {
    port_ = FreePort();
    store_config_.relay_port_min = 40100;
    store_config_.relay_port_max = 40119;
    store_ = std::make_unique<LeaseStore>(store_config_);
    auth_ = std::make_unique<TokenAuth>(TokenOf(kToken));
    control_ = std::make_unique<ControlPlane>(store_.get(), &*auth_);
    server_ = std::make_unique<ThreadedServer>(
        [this](const HttpServer::Request& request,
               HttpServer::Response* response) {
          control_->Handle(request, response);
        });
    ASSERT_TRUE(server_->Start(port_));
  }

  void TearDown() override {
    server_->Stop();
    server_.reset();
    control_.reset();
    auth_.reset();
    store_.reset();
  }

  int port_ = 0;
  LeaseStore::Config store_config_;
  std::unique_ptr<LeaseStore> store_;
  std::unique_ptr<TokenAuth> auth_;
  std::unique_ptr<ControlPlane> control_;
  std::unique_ptr<ThreadedServer> server_;
};

// The server alone, no control plane: two calls over two connections.
TEST(HttpServerAloneTest, TwoCallsSurvive) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    static_cast<void>(request);
    response->status = 200;
    response->body = "ok";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  HttpServer::Response first = HttpCall(port, "GET", "/a", "");
  EXPECT_EQ(first.status, 200);
  HttpServer::Response second = HttpCall(port, "GET", "/b", "");
  EXPECT_EQ(second.status, 200);
  server.Stop();
}

// The control plane without sockets: call the handler directly, the way
// the store and json behave under repeated calls.
TEST(ControlPlaneInlineTest, RepeatedHandlesSurvive) {
  LeaseStore::Config store_config;
  store_config.relay_port_min = 40100;
  store_config.relay_port_max = 40119;
  LeaseStore store(store_config);
  TokenAuth auth;
  auth.SetForTest(kToken);
  ControlPlane control(&store, &auth);
  for (int i = 0; i < 2; ++i) {
    HttpServer::Request request;
    request.method = "POST";
    request.target = "/v1/leases";
    request.headers = {{"authorization", "Bearer " + std::string(kToken)},
                       {"content-length", "52"}};
    request.body =
        "{\"session_id\":\"sess-x\",\"endpoint_role\":\"controlled\","
        "\"want\":3}";
    request.client = "127.0.0.1:1";
    HttpServer::Response response;
    control.Handle(request, &response);
    EXPECT_EQ(response.status, 200);
  }
}

// The server with RTC_LOG access logging in the handler, the shape of
// ControlPlane::AccessLog.
TEST(HttpServerAloneTest, TwoCallsWithAccessLog) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    RTC_LOG(LS_INFO) << "http " << request.method << " " << request.target
                     << " -> 200 from " << request.client;
    static_cast<void>(request);
    response->status = 200;
    response->body = "ok";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  HttpServer::Response first = HttpCall(port, "GET", "/a", "");
  EXPECT_EQ(first.status, 200);
  HttpServer::Response second = HttpCall(port, "GET", "/b", "");
  EXPECT_EQ(second.status, 200);
  server.Stop();
}

// Same, with an authorization header on the second call and a body POST,
// the shape of the round trip test.
TEST(HttpServerAloneTest, TwoCallsWithAuthHeaderAndBody) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    static_cast<void>(request);
    response->status = 200;
    response->body = "{\"lease\":true}";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  HttpServer::Response first = HttpCall(port, "GET", "/a", "");
  EXPECT_EQ(first.status, 200);
  HttpServer::Response second = HttpCall(port, "GET", "/b", "",
                                         "Bearer token");
  EXPECT_EQ(second.status, 200);
  Json::Value body(Json::objectValue);
  body["session_id"] = "s";
  body["endpoint_role"] = "controlled";
  body["want"] = 4;
  Json::StreamWriterBuilder builder;
  builder["indentation"] = "";
  HttpServer::Response third = HttpCall(port, "POST", "/v1/leases",
                                        Json::writeString(builder, body),
                                        "Bearer token");
  EXPECT_EQ(third.status, 200);
  server.Stop();
}

// Two GETs with an auth header on the second.
TEST(HttpServerAloneTest, TwoGetsWithAuthSurvive) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    static_cast<void>(request);
    response->status = 200;
    response->body = "ok";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  EXPECT_EQ(HttpCall(port, "GET", "/a", "").status, 200);
  EXPECT_EQ(HttpCall(port, "GET", "/b", "", "Bearer token").status, 200);
  server.Stop();
}

// Three GETs, the third with a body: same shape as the failing combo
// minus the auth header.
TEST(HttpServerAloneTest, ThreeGetsThirdWithBody) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    response->status = 200;
    response->body = "ok";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  EXPECT_EQ(HttpCall(port, "GET", "/a", "").status, 200);
  EXPECT_EQ(HttpCall(port, "GET", "/b", "").status, 200);
  EXPECT_EQ(HttpCall(port, "POST", "/c", "body-body-body").status, 200);
  server.Stop();
}

// GET, GET+auth, POST+auth (no body): narrows the failing combo.
TEST(HttpServerAloneTest, GetGetAuthPostAuthNoBody) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    static_cast<void>(request);
    response->status = 200;
    response->body = "ok";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  EXPECT_EQ(HttpCall(port, "GET", "/a", "").status, 200);
  EXPECT_EQ(HttpCall(port, "GET", "/b", "", "Bearer t").status, 200);
  EXPECT_EQ(HttpCall(port, "POST", "/c", "", "Bearer t").status, 200);
  server.Stop();
}

// GET, POST+auth+body: two calls only.
TEST(HttpServerAloneTest, GetThenPostAuthBody) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    static_cast<void>(request);
    response->status = 200;
    response->body = "ok";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  EXPECT_EQ(HttpCall(port, "GET", "/a", "").status, 200);
  EXPECT_EQ(HttpCall(port, "POST", "/b", "hello", "Bearer t").status, 200);
  server.Stop();
}

// Two POSTs with bodies, no auth header.
TEST(HttpServerAloneTest, TwoPostsSurvive) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    response->status = 200;
    response->body = "ok";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  EXPECT_EQ(HttpCall(port, "POST", "/a", "one").status, 200);
  EXPECT_EQ(HttpCall(port, "POST", "/b", "two").status, 200);
  server.Stop();
}

// Three plain GETs: is the corruption call count or body driven?
TEST(HttpServerAloneTest, ThreeGetsSurvive) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    static_cast<void>(request);
    response->status = 200;
    response->body = "ok";
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(HttpCall(port, "GET", "/x", "").status, 200);
  }
  server.Stop();
}

// One call whose request has a body.
TEST(HttpServerAloneTest, SinglePostSurvives) {
  ThreadedServer server([](const HttpServer::Request& request,
                           HttpServer::Response* response) {
    response->status = 200;
    response->body = request.body;
  });
  const int port = FreePort();
  ASSERT_TRUE(server.Start(port));
  EXPECT_EQ(HttpCall(port, "POST", "/p", "hello world").status, 200);
  server.Stop();
}

TEST_F(ControlPlaneHttpTest, HealthzIsOpenAndV1NeedsTheToken) {
  HttpServer::Response health = HttpCall(port_, "GET", "/healthz", "");
  EXPECT_EQ(health.status, 200);
  EXPECT_EQ(health.body, "ok");

  EXPECT_EQ(HttpCall(port_, "GET", "/v1/stats", "").status, 401);
  EXPECT_EQ(HttpCall(port_, "GET", "/v1/stats", "",
                     AuthorizationHeader("wrong"))
                .status,
            401);
}

TEST_F(ControlPlaneHttpTest, LeaseRoundTripOverHttp) {
  const std::string auth = AuthorizationHeader(kToken);
  Json::Value request(Json::objectValue);
  request["session_id"] = "sess-1";
  request["endpoint_role"] = "controlled";
  request["want"] = 5;
  Json::StreamWriterBuilder builder;
  builder["indentation"] = "";
  const std::string body = Json::writeString(builder, request);
  HttpServer::Response response =
      HttpCall(port_, "POST", "/v1/leases", body, auth);
  ASSERT_EQ(response.status, 200);
  Json::Value lease;
  ASSERT_TRUE(Json::Reader().parse(response.body, lease));
  EXPECT_GT(lease["ttl_ms"].asInt64(), 0);
  EXPECT_EQ(lease["paths"].size(), 5u);
  EXPECT_EQ(lease["paths"][0]["kind"].asString(), "relay");
  EXPECT_EQ(lease["paths"][0]["endpoint"].asString(), "127.0.0.1:40100");
  EXPECT_EQ(lease["paths"][0]["quota_kbps"].asInt(),
            store_config_.path_quota_kbps);
  const std::string lease_id = lease["lease_id"].asString();

  // The controller role reads the same paths (idempotent pairing).
  request["endpoint_role"] = "controller";
  const std::string controller_body = Json::writeString(builder, request);
  HttpServer::Response controller_response =
      HttpCall(port_, "POST", "/v1/leases", controller_body,
               auth);
  ASSERT_EQ(controller_response.status, 200);
  Json::Value controller_lease;
  ASSERT_TRUE(Json::Reader().parse(controller_response.body,
                                   controller_lease));
  EXPECT_EQ(controller_lease["lease_id"].asString(), lease_id);
  EXPECT_EQ(controller_lease["paths"][4]["path_id"].asString(),
            lease["paths"][4]["path_id"].asString());

  // Renewal.
  HttpServer::Response renewed = HttpCall(
      port_, "POST", "/v1/leases/" + lease_id + "/renew", "", auth);
  EXPECT_EQ(renewed.status, 200);

  // Usage.
  Json::Value usage(Json::objectValue);
  usage["lease_id"] = lease_id;
  usage["window_ms"] = 10000;
  Json::Value path_usage(Json::objectValue);
  path_usage["path_id"] = "relay-40100";
  path_usage["tx_bytes"] = Json::UInt64(1234);
  path_usage["rx_bytes"] = Json::UInt64(1000);
  path_usage["lost_packets"] = Json::UInt64(3);
  path_usage["expected_packets"] = Json::UInt64(30);
  usage["paths"].append(path_usage);
  EXPECT_EQ(HttpCall(port_, "POST", "/v1/usage",
                     Json::writeString(builder, usage), auth)
                .status,
            200);
  HttpServer::Response stats =
      HttpCall(port_, "GET", "/v1/stats", "", auth);
  ASSERT_EQ(stats.status, 200);
  Json::Value stats_body;
  ASSERT_TRUE(Json::Reader().parse(stats.body, stats_body));
  EXPECT_EQ(stats_body["sessions"].asInt(), 1);
  bool found = false;
  for (const Json::Value& path : stats_body["paths"]) {
    if (path["path_id"].asString() == "relay-40100") {
      EXPECT_EQ(path["tx_bytes"].asUInt64(), 1234u);
      found = true;
    }
  }
  EXPECT_TRUE(found);

  // Release, then the lease is gone everywhere.
  EXPECT_EQ(HttpCall(port_, "DELETE",
                     "/v1/leases/" + lease_id, "", auth)
                .status,
            204);
  EXPECT_EQ(HttpCall(port_, "POST",
                     "/v1/leases/" + lease_id + "/renew", "", auth)
                .status,
            404);
  EXPECT_EQ(HttpCall(port_, "POST", "/v1/usage",
                     Json::writeString(builder, usage), auth)
                .status,
            404);
  EXPECT_EQ(HttpCall(port_, "GET", "/v1/stats", "", auth)
                .status,
            200);
  Json::Value empty_stats;
  ASSERT_TRUE(Json::Reader().parse(
      HttpCall(port_, "GET", "/v1/stats", "", auth).body,
      empty_stats));
  EXPECT_EQ(empty_stats["sessions"].asInt(), 0);
  // The lifecycle the summary and the operators read: both roles asked
  // once (2), one grant, one renewal, one usage window, one release.
  EXPECT_EQ(empty_stats["lease_requests_ok"].asInt64(), 2);
  EXPECT_EQ(empty_stats["leases_granted"].asInt64(), 1);
  EXPECT_EQ(empty_stats["renewals_ok"].asInt64(), 1);
  EXPECT_EQ(empty_stats["usage_reports_ok"].asInt64(), 1);
  EXPECT_EQ(empty_stats["leases_released"].asInt64(), 1);
}

TEST_F(ControlPlaneHttpTest, MalformedRequestsAre400) {
  const std::string auth = AuthorizationHeader(kToken);
  EXPECT_EQ(
      HttpCall(port_, "POST", "/v1/leases", "not json", auth)
          .status,
      400);
  EXPECT_EQ(HttpCall(port_, "POST", "/v1/leases", "{}", auth)
                .status,
            400);
  EXPECT_EQ(HttpCall(
                port_, "POST", "/v1/leases",
                "{\"session_id\":\"s\",\"endpoint_role\":\"weird\"}",
                auth)
                .status,
            400);
  EXPECT_EQ(HttpCall(port_, "GET", "/v1/nothing", "", auth)
                .status,
            404);
}

// The UDP relay: learning, forwarding, third party rejection.
TEST(RelayTest, LearnsTwoPeersAndForwardsBetweenThem) {
  RelayServer relay;
  std::string error;
  ASSERT_TRUE(relay.Start("127.0.0.1", 40200, 40202, &error)) << error;
  const std::vector<pollfd> fds = relay.fds();
  ASSERT_EQ(fds.size(), 3u);

  const int endpoint_a = ::socket(AF_INET, SOCK_DGRAM, 0);
  const int endpoint_b = ::socket(AF_INET, SOCK_DGRAM, 0);
  const int eavesdropper = ::socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in bind_a{};
  bind_a.sin_family = AF_INET;
  bind_a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(endpoint_a, reinterpret_cast<sockaddr*>(&bind_a),
                   sizeof(bind_a)),
            0);
  ASSERT_EQ(::bind(endpoint_b, reinterpret_cast<sockaddr*>(&bind_a),
                   sizeof(bind_a)),
            0);
  ASSERT_EQ(::bind(eavesdropper, reinterpret_cast<sockaddr*>(&bind_a),
                   sizeof(bind_a)),
            0);
  socklen_t len = sizeof(bind_a);
  sockaddr_in addr_a = bind_a;
  ::getsockname(endpoint_a, reinterpret_cast<sockaddr*>(&addr_a), &len);
  sockaddr_in addr_b = bind_a;
  ::getsockname(endpoint_b, reinterpret_cast<sockaddr*>(&addr_b), &len);

  const auto send_to_relay = [&](int fd, int port, const std::string& data) {
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(static_cast<uint16_t>(port));
    dest.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::sendto(fd, data.data(), data.size(), 0,
                       reinterpret_cast<sockaddr*>(&dest), sizeof(dest)),
              static_cast<ssize_t>(data.size()));
    // The server runs on this thread: drain its sockets directly.
    relay.OnPollEvent(pollfd{fds[static_cast<size_t>(port - 40200)].fd,
                             POLLIN, POLLIN});
  };

  send_to_relay(endpoint_a, 40200, "hello-from-a");
  send_to_relay(endpoint_b, 40200, "hello-from-b");
  // Both endpoints learned: everything either sends now reaches the
  // other.
  send_to_relay(endpoint_a, 40200, "a-to-b");
  std::vector<char> buffer(256);
  sockaddr_in from{};
  socklen_t from_len = sizeof(from);
  const ssize_t got = ::recvfrom(endpoint_b, buffer.data(), buffer.size(),
                                 MSG_DONTWAIT,
                                 reinterpret_cast<sockaddr*>(&from),
                                 &from_len);
  ASSERT_EQ(got, 6);
  EXPECT_EQ(std::string(buffer.data(), static_cast<size_t>(got)),
            "a-to-b");
  // The datagram comes from the relay socket itself: the relay re-sends
  // from the port it received on, so the source is 40200, not endpoint A.
  EXPECT_EQ(ntohs(from.sin_port), 40200);

  // A third address on the same port is dropped, not relayed.
  send_to_relay(eavesdropper, 40200, "i-am-not-invited");
  const ssize_t nothing = ::recvfrom(
      endpoint_a, buffer.data(), buffer.size(), MSG_DONTWAIT,
      reinterpret_cast<sockaddr*>(&from), &from_len);
  EXPECT_LT(nothing, 0);
  EXPECT_EQ(relay.Stats()[0].dropped_third_party, 1u);

  // Recycling the path forgets the learned endpoints.
  relay.ClearLearned(40200);
  EXPECT_EQ(relay.Stats()[0].learned, 0);

  ::close(endpoint_a);
  ::close(endpoint_b);
  ::close(eavesdropper);
  relay.Stop();
}

// The client side of the contract, driven over real loopback HTTP: a
// LeaseClient and a PathPool run request -> lease -> renew -> usage ->
// release against the server, and the server's view matches.
class LeaseClientOverHttpTest : public ::testing::Test {
 protected:
  // A synchronous HTTP binding of the LeaseServer seam - the production
  // form of this class is M3's nearo/client; the test uses the same wire
  // contract directly.
  class HttpLeaseServer : public multipath::LeaseServer {
   public:
    HttpLeaseServer(int port, const std::string& token)
        : port_(port), authorization_(AuthorizationHeader(token)) {}

    multipath::LeaseCallResult RequestLease(
        const multipath::LeaseRequest& request) override {
      Json::Value body(Json::objectValue);
      body["session_id"] = request.client_session_uuid;
      body["endpoint_role"] =
          request.role == multipath::LeaseEndpointRole::kController
              ? "controller"
              : "controlled";
      body["want"] = request.want_paths;
      body["region"] = request.region;
      Json::StreamWriterBuilder builder;
      builder["indentation"] = "";
      return RoundTrip("POST", "/v1/leases",
                       Json::writeString(builder, body));
    }

    multipath::LeaseCallResult RenewLease(
        const std::string& lease_id) override {
      return RoundTrip("POST", "/v1/leases/" + lease_id + "/renew", "");
    }

    multipath::LeaseCallResult ReportUsage(
        const multipath::UsageReport& report) override {
      Json::Value body(Json::objectValue);
      body["lease_id"] = report.lease_id;
      body["window_ms"] = Json::Int64(report.window_ms);
      Json::Value paths(Json::arrayValue);
      for (const multipath::UsagePathReport& path : report.paths) {
        Json::Value item(Json::objectValue);
        item["path_id"] = path.path_id;
        item["tx_bytes"] = Json::UInt64(path.tx_bytes);
        item["rx_bytes"] = Json::UInt64(path.rx_bytes);
        item["lost_packets"] = Json::UInt64(path.lost_packets);
        item["expected_packets"] = Json::UInt64(path.expected_packets);
        if (path.evicted_reason != multipath::EvictionCause::kNone) {
          item["evicted_reason"] =
              multipath::EvictionCauseToString(path.evicted_reason);
        }
        paths.append(item);
      }
      body["paths"] = paths;
      Json::StreamWriterBuilder builder;
      builder["indentation"] = "";
      return RoundTrip("POST", "/v1/usage",
                       Json::writeString(builder, body));
    }

    void ReleaseLease(const std::string& lease_id) override {
      HttpCall(port_, "DELETE", "/v1/leases/" + lease_id, "",
               authorization_);
    }

   private:
    multipath::LeaseCallResult RoundTrip(const std::string& method,
                                         const std::string& target,
                                         const std::string& body) {
      multipath::LeaseCallResult result;
      const HttpServer::Response response =
          HttpCall(port_, method, target, body, authorization_);
      if (response.status == 200) {
        result.code = multipath::LeaseCallResult::Code::kOk;
        Json::Value lease;
        if (!Json::Reader().parse(response.body, lease)) {
          result.code = multipath::LeaseCallResult::Code::kMalformed;
          return result;
        }
        result.lease.lease_id = lease.get("lease_id", "").asString();
        result.lease.ttl_ms = lease.get("ttl_ms", 0).asInt64();
        if (lease.isMember("total_quota_kbps")) {
          result.lease.total_quota_kbps =
              lease["total_quota_kbps"].asInt64();
        }
        for (const Json::Value& item : lease["paths"]) {
          multipath::LeasedPath path;
          path.path_id = item.get("path_id", "").asString();
          path.kind = multipath::LeasePathKind::kRelay;
          path.endpoint = item.get("endpoint", "").asString();
          path.quota_kbps = item.get("quota_kbps", 0).asInt();
          path.ttl_ms = item.get("ttl_ms", 0).asInt64();
          result.lease.paths.push_back(path);
        }
      } else if (response.status == 404) {
        result.code = multipath::LeaseCallResult::Code::kNotFound;
      } else if (response.status == 503) {
        result.code = multipath::LeaseCallResult::Code::kServerError;
      } else if (response.status == 0) {
        result.code = multipath::LeaseCallResult::Code::kUnavailable;
      } else {
        result.code = multipath::LeaseCallResult::Code::kServerError;
      }
      return result;
    }

    int port_;
    std::string authorization_;
  };

  // The session side of the pool seam: a recorder.
  class RecorderSink : public multipath::PathPool::Sink {
   public:
    bool HasPath(const std::string& path_id) const override {
      return path_ids.count(path_id) != 0;
    }
    void AddLeasedCandidate(const multipath::LeasedPath& path) override {
      path_ids.insert(path.path_id);
      quotas[path.path_id] = path.quota_kbps;
      ++added;
    }
    void ReviveLeasedCandidate(
        const multipath::LeasedPath& path) override {
      quotas[path.path_id] = path.quota_kbps;
    }
    void SetPathQuota(const std::string& path_id,
                      int quota_kbps) override {
      quotas[path_id] = quota_kbps;
    }
    void SetTotalQuotaKbps(int quota_kbps) override { total_quota = quota_kbps; }
    void RetirePath(const std::string& path_id) override {
      retired.insert(path_id);
    }
    std::optional<multipath::UsageReport> CollectUsage(
        int64_t window_ms) override {
      multipath::UsageReport report;
      report.window_ms = window_ms;
      multipath::UsagePathReport path;
      path.path_id = "relay-40300";
      path.tx_bytes = 1000;
      path.rx_bytes = 900;
      path.lost_packets = 1;
      path.expected_packets = 10;
      report.paths.push_back(path);
      return report;
    }
    std::set<std::string> path_ids;
    std::map<std::string, int> quotas;
    std::set<std::string> retired;
    int total_quota = 0;
    int added = 0;
  };

  void SetUp() override {
    port_ = FreePort();
    LeaseStore::Config store_config;
    store_config.relay_port_min = 40300;
    store_config.relay_port_max = 40304;
    store_config.lease_ttl_ms = 2000;
    store_config.path_quota_kbps = 4000;
    store_ = std::make_unique<LeaseStore>(store_config);
    auth_ = std::make_unique<TokenAuth>(TokenOf(kToken));
    control_ = std::make_unique<ControlPlane>(store_.get(), &*auth_);
    server_ = std::make_unique<ThreadedServer>(
        [this](const HttpServer::Request& request,
               HttpServer::Response* response) {
          control_->Handle(request, response);
        });
    ASSERT_TRUE(server_->Start(port_));
  }

  void TearDown() override {
    server_->Stop();
    server_.reset();
    control_.reset();
    auth_.reset();
    store_.reset();
  }

  int port_ = 0;
  std::unique_ptr<LeaseStore> store_;
  std::unique_ptr<TokenAuth> auth_;
  std::unique_ptr<ControlPlane> control_;
  std::unique_ptr<ThreadedServer> server_;
};

TEST_F(LeaseClientOverHttpTest, RequestRenewUsageReleaseOverLoopbackHttp) {
  RecorderSink sink;
  multipath::PathPool::Config pool_config;
  pool_config.bind = [](const multipath::LeasedPath& path) {
    return !path.endpoint.empty();
  };
  multipath::PathPool pool(pool_config, &sink);
  multipath::LeaseClientConfig client_config;
  client_config.client_session_uuid = "integration-1";
  client_config.role = multipath::LeaseEndpointRole::kControlled;
  client_config.want_paths = 4;
  client_config.usage_interval_ms = 500;
  client_config.request_retry_base_ms = 50;
  client_config.renew_retry_base_ms = 50;
  HttpLeaseServer server(port_, kToken);
  multipath::LeaseClient client(client_config, &server, &pool);

  const Timestamp start = Timestamp::Millis(NowMs());
  client.Start(start);
  // The first tick requests; the next applies nothing yet (the response
  // is synchronous here, so the lease is already held).
  client.Tick(start + TimeDelta::Millis(10));
  EXPECT_TRUE(client.has_lease());
  EXPECT_EQ(sink.added, 4);
  EXPECT_EQ(sink.total_quota, 16000);
  EXPECT_EQ(sink.quotas["relay-40300"], 4000);
  const std::string lease_id = client.lease_id();
  EXPECT_TRUE(store_->HasLease(lease_id));

  // Renewal runs inside the TTL (2 s, renewed at 80%): tick past it.
  client.Tick(start + TimeDelta::Millis(1700));
  EXPECT_TRUE(client.has_lease());
  EXPECT_EQ(client.lease_id(), lease_id);

  // Usage reports every 500 ms while the lease is held: the ticks at
  // 1.7 s and 2.2 s drain two windows, so the counters are the two
  // windows' sum.
  client.Tick(start + TimeDelta::Millis(2200));
  const LeaseStore::Stats stats = store_->GetStats();
  ASSERT_EQ(stats.paths.size(), 5u);
  EXPECT_EQ(stats.paths[0].tx_bytes, 2000u);
  EXPECT_EQ(stats.paths[0].lost_packets, 2u);
  EXPECT_EQ(stats.paths[0].expected_packets, 20u);

  // Release: the server forgets the lease, the paths go back to the pool.
  client.Stop(start + TimeDelta::Millis(2400));
  EXPECT_FALSE(store_->HasLease(lease_id));
  EXPECT_EQ(store_->GetStats().paths_allocated, 0);

  // The lifecycle, as an operator reads it off /v1/stats: one lease that
  // both ends of the demo share, answered requests, renewals, usage
  // windows, one release.
  const LeaseStore::Stats counters = store_->GetStats();
  EXPECT_EQ(counters.leases_granted, 1);
  EXPECT_GE(counters.lease_requests_ok, 1);
  EXPECT_GE(counters.renewals_ok, 1);
  EXPECT_GE(counters.usage_reports_ok, 2);
  EXPECT_EQ(counters.leases_released, 1);
}

TEST_F(LeaseClientOverHttpTest, BadTokenDegradesWithoutALease) {
  RecorderSink sink;
  multipath::PathPool::Config pool_config;
  pool_config.bind = [](const multipath::LeasedPath& path) {
    return true;
  };
  multipath::PathPool pool(pool_config, &sink);
  multipath::LeaseClientConfig client_config;
  client_config.client_session_uuid = "integration-2";
  client_config.request_retry_base_ms = 50;
  HttpLeaseServer server(port_, "wrong-token");
  multipath::LeaseClient client(client_config, &server, &pool);

  const Timestamp start = Timestamp::Millis(NowMs());
  client.Start(start);
  client.Tick(start + TimeDelta::Millis(10));
  EXPECT_FALSE(client.has_lease());
  EXPECT_EQ(sink.added, 0);
  // The client backs off, it does not spin.
  EXPECT_GT(client.next_attempt_at().value_or(Timestamp::MinusInfinity()),
            start + TimeDelta::Millis(10));
}

}  // namespace
}  // namespace nearo
}  // namespace webrtc
