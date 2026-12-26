/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/client/http_lease_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>

#include "json/json.h"
#include "modules/multipath/lease_types.h"

namespace webrtc {
namespace nearo {
namespace {

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// One HTTP/1.1 round trip over loopback TCP, `Connection: close`. 0 on
// any failure (the caller maps it to kUnavailable).
int HttpExchange(const std::string& host,
                 int port,
                 const std::string& request,
                 std::string* response,
                 int64_t deadline_ms) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return 0;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  if (::inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) {
    ::close(fd);
    return 0;
  }
  if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
      0) {
    ::close(fd);
    return 0;
  }
  const int flags = ::fcntl(fd, F_GETFL, 0);
  ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  size_t sent = 0;
  while (sent < request.size() && NowMs() < deadline_ms) {
    const std::string remaining = request.substr(sent);
    const ssize_t n =
        ::send(fd, remaining.data(), remaining.size(), MSG_DONTWAIT);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      ::close(fd);
      return 0;
    }
    pollfd wait = pollfd{fd, POLLOUT, 0};
    ::poll(&wait, 1, 20);
  }
  if (sent < request.size()) {
    ::close(fd);
    return 0;
  }
  while (NowMs() < deadline_ms) {
    std::vector<char> buffer(4096);
    const ssize_t n = ::recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (n > 0) {
      response->append(buffer.data(), static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
      ::close(fd);
      return 0;
    } else {
      pollfd wait = pollfd{fd, POLLIN, 0};
      ::poll(&wait, 1, 20);
    }
  }
  ::close(fd);
  return 1;
}

// Splits a raw response into status and body.
bool SplitResponse(const std::string& raw, int* status, std::string* body) {
  const size_t head_end = raw.find("\r\n\r\n");
  if (head_end == std::string::npos || raw.rfind("HTTP/1.1 ", 0) != 0) {
    return false;
  }
  const size_t sp = raw.find(' ');
  *status = std::atoi(raw.substr(sp + 1, 3).c_str());
  *body = raw.substr(head_end + 4);
  return true;
}

std::string JsonText(const Json::Value& root) {
  Json::StreamWriterBuilder builder;
  builder["indentation"] = "";
  return Json::writeString(builder, root);
}

}  // namespace

HttpLeaseServer::HttpLeaseServer(std::string host, int port,
                                 std::string token)
    : host_(std::move(host)),
      port_(port),
      authorization_("Bearer " + std::move(token)) {}

multipath::LeaseCallResult HttpLeaseServer::RoundTrip(
    const std::string& method,
    const std::string& target,
    const std::string& body) {
  multipath::LeaseCallResult result;
  std::string request = method + " " + target + " HTTP/1.1\r\nHost: " +
                        host_ + "\r\n";
  request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  request += "Authorization: " + authorization_ + "\r\n";
  request += "Connection: close\r\n\r\n" + body;
  std::string raw;
  if (HttpExchange(host_, port_, request, &raw, NowMs() + 3000) == 0) {
    result.code = multipath::LeaseCallResult::Code::kUnavailable;
    return result;
  }
  int status = 0;
  std::string response_body;
  if (!SplitResponse(raw, &status, &response_body)) {
    result.code = multipath::LeaseCallResult::Code::kMalformed;
    return result;
  }
  if (status == 404) {
    result.code = multipath::LeaseCallResult::Code::kNotFound;
    return result;
  }
  if (status != 200) {
    result.code = multipath::LeaseCallResult::Code::kServerError;
    return result;
  }
  result.code = multipath::LeaseCallResult::Code::kOk;
  Json::Value lease;
  Json::Reader reader;
  if (!reader.parse(response_body, lease) ||
      !lease.isMember("lease_id")) {
    result.code = multipath::LeaseCallResult::Code::kMalformed;
    return result;
  }
  result.lease.lease_id = lease["lease_id"].asString();
  result.lease.ttl_ms = lease.get("ttl_ms", 0).asInt64();
  if (lease.isMember("total_quota_kbps")) {
    result.lease.total_quota_kbps = lease["total_quota_kbps"].asInt64();
  }
  for (const Json::Value& item : lease["paths"]) {
    multipath::LeasedPath path;
    path.path_id = item.get("path_id", "").asString();
    path.kind = item.get("kind", "relay").asString() == "direct"
                    ? multipath::LeasePathKind::kDirect
                    : multipath::LeasePathKind::kRelay;
    path.endpoint = item.get("endpoint", "").asString();
    path.quota_kbps = item.get("quota_kbps", 0).asInt();
    path.ttl_ms = item.get("ttl_ms", 0).asInt64();
    result.lease.paths.push_back(path);
  }
  return result;
}

multipath::LeaseCallResult HttpLeaseServer::RequestLease(
    const multipath::LeaseRequest& request) {
  Json::Value body(Json::objectValue);
  body["session_id"] = request.client_session_uuid;
  body["endpoint_role"] =
      request.role == multipath::LeaseEndpointRole::kController
          ? "controller"
          : "controlled";
  body["want"] = request.want_paths;
  body["region"] = request.region;
  return RoundTrip("POST", "/v1/leases", JsonText(body));
}

multipath::LeaseCallResult HttpLeaseServer::RenewLease(
    const std::string& lease_id) {
  return RoundTrip("POST", "/v1/leases/" + lease_id + "/renew", "");
}

multipath::LeaseCallResult HttpLeaseServer::ReportUsage(
    const multipath::UsageReport& report) {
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
  return RoundTrip("POST", "/v1/usage", JsonText(body));
}

void HttpLeaseServer::ReleaseLease(const std::string& lease_id) {
  // Fire and forget, the way the seam defines it.
  std::string raw;
  std::string request = "DELETE /v1/leases/" + lease_id + " HTTP/1.1\r\n";
  request += "Host: " + host_ + "\r\nAuthorization: " + authorization_ +
             "\r\nConnection: close\r\n\r\n";
  HttpExchange(host_, port_, request, &raw, NowMs() + 3000);
}

}  // namespace nearo
}  // namespace webrtc
