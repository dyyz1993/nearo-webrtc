/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/lease/control_plane.h"

#include <chrono>

#include "json/json.h"
#include <cstdio>

#include "rtc_base/logging.h"

namespace webrtc {
namespace nearo {
namespace {

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool ParseBody(const HttpServer::Request& request, Json::Value* root) {
  if (request.body.empty()) {
    return false;
  }
  Json::Reader reader;
  return reader.parse(request.body, *root);
}

std::string JsonOf(const Json::Value& root) {
  Json::StreamWriterBuilder builder;
  builder["indentation"] = "";
  return Json::writeString(builder, root);
}

std::string LeaseJson(const LeaseStore::Lease& lease, int64_t now_ms) {
  Json::Value root(Json::objectValue);
  root["lease_id"] = lease.lease_id;
  // Relative lifetime, the same shape the client's types carry: a
  // client scheduling renewal against a foreign clock breaks under skew.
  int64_t ttl = lease.expires_at_ms - now_ms;
  if (ttl < 0) {
    ttl = 0;
  }
  root["ttl_ms"] = Json::Int64(ttl);
  root["total_quota_kbps"] = Json::Int64(lease.total_quota_kbps);
  Json::Value paths(Json::arrayValue);
  for (const LeaseStore::LeasedPath& path : lease.paths) {
    Json::Value item(Json::objectValue);
    item["path_id"] = path.path_id;
    item["kind"] = "relay";
    item["endpoint"] = path.endpoint;
    item["quota_kbps"] = path.quota_kbps;
    item["ttl_ms"] = Json::Int64(path.ttl_ms);
    paths.append(item);
  }
  root["paths"] = paths;
  return JsonOf(root);
}

}  // namespace

ControlPlane::ControlPlane(LeaseStore* store, const TokenAuth* auth)
    : store_(store), auth_(auth) {}

void ControlPlane::Handle(const HttpServer::Request& request,
                          HttpServer::Response* out) {
  const int64_t started_us = NowUs();
  out->status = 404;
  out->body = "{\"error\":\"not found\"}";
  std::string auth_state = "ok";
  std::string subject;
  if (request.target == "/healthz") {
    // Open on purpose: a load balancer's probe carries no token.
    out->status = 200;
    out->content_type = "text/plain";
    out->body = "ok";
    AccessLog(request, *out, started_us, auth_state, subject);
    return;
  }
  if (request.target.rfind("/v1/", 0) == 0) {
    if (!auth_->Authorize(HeaderOf(request, "authorization"))) {
      out->status = 401;
      out->body = "{\"error\":\"unauthorized\"}";
      auth_state = "reject";
    } else {
      Route(request, out, &subject);
    }
  }
  AccessLog(request, *out, started_us, auth_state, subject);
}

std::string ControlPlane::HeaderOf(const HttpServer::Request& request,
                                   const char* name) {
  return HttpServer::Header(request, name);
}

int64_t ControlPlane::NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void ControlPlane::Route(const HttpServer::Request& request,
                         HttpServer::Response* out,
                         std::string* subject) {
  const std::string& target = request.target;
  const std::string& method = request.method;
  if (method == "POST" && target == "/v1/leases") {
    RequestLease(request, out, subject);
    return;
  }
  // POST /v1/leases/{id}/renew
  if (method == "POST" && target.size() > 17 &&
      target.compare(0, 11, "/v1/leases/") == 0 &&
      target.compare(target.size() - 6, 6, "/renew") == 0) {
    *subject = target.substr(11, target.size() - 17);
    RenewLease(*subject, out);
    return;
  }
  if (method == "POST" && target == "/v1/usage") {
    ReportUsage(request, out, subject);
    return;
  }
  if (method == "DELETE" && target.size() > 11 &&
      target.compare(0, 11, "/v1/leases/") == 0) {
    *subject = target.substr(11);
    ReleaseLease(*subject, out);
    return;
  }
  if (method == "GET" && target == "/v1/stats") {
    Stats(out);
    return;
  }
}

void ControlPlane::RequestLease(const HttpServer::Request& request,
                                HttpServer::Response* out,
                                std::string* subject) {
  Json::Value body(Json::objectValue);
  if (!ParseBody(request, &body) || !body.isMember("session_id") ||
      !body.isMember("endpoint_role") || !body["session_id"].isString() ||
      !body["endpoint_role"].isString()) {
    out->status = 400;
    out->body = "{\"error\":\"malformed request\"}";
    return;
  }
  const std::string session_id = body["session_id"].asString();
  const std::string role = body["endpoint_role"].asString();
  int want = 20;
  if (body.isMember("want")) {
    if (!body["want"].isInt()) {
      out->status = 400;
      out->body = "{\"error\":\"want must be an integer\"}";
      return;
    }
    want = body["want"].asInt();
  }
  const std::string region =
      body.isMember("region") && body["region"].isString()
          ? body["region"].asString()
          : "";
  LeaseStore::Lease lease;
  const LeaseStore::CallResult result =
      store_->RequestLease(session_id, role, want, region, NowMs(), &lease);
  *subject = session_id;
  if (result == LeaseStore::CallResult::kOk) {
    out->status = 200;
    out->body = LeaseJson(lease, NowMs());
    return;
  }
  if (result == LeaseStore::CallResult::kBadRequest) {
    out->status = 400;
    out->body = "{\"error\":\"malformed request\"}";
    return;
  }
  out->status = 503;
  out->body = "{\"error\":\"at capacity\"}";
}

void ControlPlane::RenewLease(const std::string& lease_id,
                              HttpServer::Response* out) {
  LeaseStore::Lease lease;
  const LeaseStore::CallResult result =
      store_->RenewLease(lease_id, NowMs(), &lease);
  if (result != LeaseStore::CallResult::kOk) {
    out->status = 404;
    out->body = "{\"error\":\"lease not found\"}";
    return;
  }
  out->status = 200;
  out->body = LeaseJson(lease, NowMs());
}

void ControlPlane::ReleaseLease(const std::string& lease_id,
                                HttpServer::Response* out) {
  // Idempotent: a teardown the server already swept is still a done
  // teardown.
  store_->ReleaseLease(lease_id);
  out->status = 204;
  out->body.clear();
}

void ControlPlane::ReportUsage(const HttpServer::Request& request,
                               HttpServer::Response* out,
                               std::string* subject) {
  Json::Value body(Json::objectValue);
  if (!ParseBody(request, &body) || !body.isMember("lease_id") ||
      !body["lease_id"].isString()) {
    out->status = 400;
    out->body = "{\"error\":\"malformed request\"}";
    return;
  }
  const std::string lease_id = body["lease_id"].asString();
  *subject = lease_id;
  std::vector<LeaseStore::UsagePath> paths;
  if (body.isMember("paths") && body["paths"].isArray()) {
    for (const Json::Value& item : body["paths"]) {
      LeaseStore::UsagePath path;
      path.path_id = item.get("path_id", "").asString();
      path.tx_bytes = item.get("tx_bytes", 0).asUInt64();
      path.rx_bytes = item.get("rx_bytes", 0).asUInt64();
      path.lost_packets = item.get("lost_packets", 0).asUInt64();
      path.expected_packets = item.get("expected_packets", 0).asUInt64();
      path.quota_overage_bytes =
          item.get("quota_overage_bytes", 0).asUInt64();
      path.evicted_reason = item.get("evicted_reason", "").asString();
      paths.push_back(path);
    }
  }
  if (!store_->ReportUsage(lease_id, paths, NowMs())) {
    out->status = 404;
    out->body = "{\"error\":\"lease not found\"}";
    return;
  }
  out->status = 200;
  out->body = "{}";
}

void ControlPlane::Stats(HttpServer::Response* out) {
  const LeaseStore::Stats stats = store_->GetStats();
  Json::Value root(Json::objectValue);
  root["sessions"] = stats.sessions;
  root["leases"] = stats.leases;
  root["paths_total"] = stats.paths_total;
  root["paths_allocated"] = stats.paths_allocated;
  // The lease lifecycle, cumulative since start. One session is one
  // lease both endpoint roles share: the demo's healthy shape is
  // granted 1, requests 2 (each end asks once), released 1.
  root["lease_requests_ok"] = Json::Int64(stats.lease_requests_ok);
  root["leases_granted"] = Json::Int64(stats.leases_granted);
  root["renewals_ok"] = Json::Int64(stats.renewals_ok);
  root["usage_reports_ok"] = Json::Int64(stats.usage_reports_ok);
  root["leases_released"] = Json::Int64(stats.leases_released);
  root["leases_expired"] = Json::Int64(stats.leases_expired);
  Json::Value paths(Json::arrayValue);
  for (const LeaseStore::PathStats& path : stats.paths) {
    Json::Value item(Json::objectValue);
    item["path_id"] = path.path_id;
    item["allocated"] = path.allocated;
    item["session_id"] = path.session_id;
    item["tx_bytes"] = Json::UInt64(path.tx_bytes);
    item["rx_bytes"] = Json::UInt64(path.rx_bytes);
    item["lost_packets"] = Json::UInt64(path.lost_packets);
    item["expected_packets"] = Json::UInt64(path.expected_packets);
    item["quota_overage_bytes"] = Json::UInt64(path.quota_overage_bytes);
    item["last_evicted_reason"] = path.last_evicted_reason;
    paths.append(item);
  }
  root["paths"] = paths;
  out->status = 200;
  out->body = JsonOf(root);
}

void ControlPlane::AccessLog(const HttpServer::Request& request,
                             const HttpServer::Response& response,
                             int64_t started_us,
                             const std::string& auth_state,
                             const std::string& subject) {
  RTC_LOG(LS_INFO) << "http " << request.method << " " << request.target
                   << " -> " << response.status << " in "
                   << (NowUs() - started_us) << "us from "
                   << request.client << " auth=" << auth_state
                   << (subject.empty() ? ""
                                       : " subject=" + subject);
}

}  // namespace nearo
}  // namespace webrtc
