/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/lease/lease_store.h"

#include <algorithm>

namespace webrtc {
namespace nearo {

LeaseStore::LeaseStore(Config config) : config_(config) {
  const int count = port_count();
  paths_.resize(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    paths_[static_cast<size_t>(i)].port = config_.relay_port_min + i;
  }
  std::random_device device;
  rng_.seed(device());
}

std::string LeaseStore::PathIdOf(int port) {
  return "relay-" + std::to_string(port);
}

LeaseStore::Lease LeaseStore::BuildLeaseView(const std::string& session_id,
                                             int64_t /*now_ms*/) const {
  // The session exists whenever this is called; `LeaseOfSession` builds
  // the wire view from the live path states.
  return LeaseOfSession(session_id).value();
}

std::string LeaseStore::NewLeaseId() {
  // 96 bits of randomness, hex. A lease id is unguessable enough that the
  // bearer token stays the only real secret.
  static const std::string kHex = "0123456789abcdef";
  std::string id;
  id.reserve(24);
  for (int i = 0; i < 24; ++i) {
    const size_t nibble = static_cast<size_t>(rng_() & 0xf);
    id.push_back(kHex[nibble]);
  }
  return std::string("lease-") + id;
}

LeaseStore::CallResult LeaseStore::RequestLease(const std::string& session_id,
                                                const std::string& role,
                                                int want,
                                                const std::string& region,
                                                int64_t now_ms,
                                                Lease* out) {
  if (session_id.empty() ||
      (role != "controlled" && role != "controller")) {
    return CallResult::kBadRequest;
  }
  const auto existing = sessions_.find(session_id);
  if (existing != sessions_.end()) {
    // Idempotent: both roles and repeat requests read the same lease.
    ++lease_requests_ok_;
    *out = BuildLeaseView(session_id, now_ms);
    return CallResult::kOk;
  }
  if (static_cast<int>(sessions_.size()) >= config_.max_sessions) {
    return CallResult::kAtCapacity;
  }
  // Fresh session: take the free ports with the least usage first. v1
  // gives every path to at most one session, so "least loaded" is "free".
  std::vector<PathState*> free_paths;
  for (PathState& path : paths_) {
    if (path.session_id.empty()) {
      free_paths.push_back(&path);
    }
  }
  if (free_paths.empty()) {
    return CallResult::kAtCapacity;
  }
  int count = want <= 0 ? 20 : want;
  count = std::min<int>(count, static_cast<int>(free_paths.size()));
  SessionState session;
  session.session_id = session_id;
  session.region = region;
  session.lease_id = NewLeaseId();
  session.expires_at_ms = now_ms + config_.lease_ttl_ms;
  for (int i = 0; i < count; ++i) {
    free_paths[static_cast<size_t>(i)]->session_id = session_id;
  }
  sessions_.emplace(session_id, session);
  lease_index_.emplace(session.lease_id, session_id);
  ++lease_requests_ok_;
  ++leases_granted_;
  *out = BuildLeaseView(session_id, now_ms);
  return CallResult::kOk;
}

LeaseStore::CallResult LeaseStore::RenewLease(const std::string& lease_id,
                                              int64_t now_ms,
                                              Lease* out) {
  const auto entry = lease_index_.find(lease_id);
  if (entry == lease_index_.end()) {
    return CallResult::kNotFound;
  }
  const auto session = sessions_.find(entry->second);
  if (session == sessions_.end()) {
    return CallResult::kNotFound;
  }
  if (session->second.expires_at_ms <= now_ms) {
    return CallResult::kNotFound;
  }
  session->second.expires_at_ms = now_ms + config_.lease_ttl_ms;
  ++renewals_ok_;
  *out = BuildLeaseView(session->second.session_id, now_ms);
  return CallResult::kOk;
}

bool LeaseStore::ReleaseLease(const std::string& lease_id) {
  const auto entry = lease_index_.find(lease_id);
  if (entry == lease_index_.end()) {
    return false;
  }
  const std::string session_id = entry->second;
  lease_index_.erase(entry);
  sessions_.erase(session_id);
  FreePathsOf(session_id);
  ++leases_released_;
  return true;
}

bool LeaseStore::ReportUsage(const std::string& lease_id,
                             const std::vector<UsagePath>& usage,
                             int64_t now_ms) {
  const auto entry = lease_index_.find(lease_id);
  if (entry == lease_index_.end()) {
    return false;
  }
  const auto session = sessions_.find(entry->second);
  if (session == sessions_.end()) {
    return false;
  }
  if (session->second.expires_at_ms <= now_ms) {
    return false;
  }
  const std::string session_id = entry->second;
  for (const UsagePath& path_usage : usage) {
    for (PathState& path : paths_) {
      if (path.session_id != session_id ||
          path_usage.path_id != PathIdOf(path.port)) {
        continue;
      }
      path.tx_bytes += path_usage.tx_bytes;
      path.rx_bytes += path_usage.rx_bytes;
      path.lost_packets += path_usage.lost_packets;
      path.expected_packets += path_usage.expected_packets;
      path.quota_overage_bytes += path_usage.quota_overage_bytes;
      if (!path_usage.evicted_reason.empty()) {
        path.last_evicted_reason = path_usage.evicted_reason;
      }
    }
  }
  ++usage_reports_ok_;
  return true;
}

void LeaseStore::SweepExpired(int64_t now_ms) {
  std::vector<std::string> expired;
  for (const auto& [session_id, session] : sessions_) {
    if (session.expires_at_ms <= now_ms) {
      expired.push_back(session_id);
    }
  }
  for (const std::string& session_id : expired) {
    const auto entry = lease_index_.find(sessions_[session_id].lease_id);
    if (entry != lease_index_.end()) {
      lease_index_.erase(entry);
    }
    sessions_.erase(session_id);
    FreePathsOf(session_id);
  }
  leases_expired_ += static_cast<int64_t>(expired.size());
}

bool LeaseStore::HasLease(const std::string& lease_id) const {
  return lease_index_.find(lease_id) != lease_index_.end();
}

std::optional<LeaseStore::Lease> LeaseStore::LeaseOfSession(
    const std::string& session_id) const {
  const auto session = sessions_.find(session_id);
  if (session == sessions_.end()) {
    return std::nullopt;
  }
  Lease lease;
  lease.lease_id = session->second.lease_id;
  lease.session_id = session_id;
  lease.region = session->second.region;
  lease.expires_at_ms = session->second.expires_at_ms;
  int64_t total = 0;
  for (const PathState& path : paths_) {
    if (path.session_id != session_id) {
      continue;
    }
    LeasedPath leased;
    leased.path_id = PathIdOf(path.port);
    leased.endpoint = config_.relay_endpoint + ":" +
                      std::to_string(path.port);
    leased.quota_kbps = config_.path_quota_kbps;
    leased.ttl_ms = config_.lease_ttl_ms;
    lease.paths.push_back(leased);
    total += config_.path_quota_kbps;
  }
  lease.total_quota_kbps = total;
  return lease;
}

void LeaseStore::FreePathsOf(const std::string& session_id) {
  for (PathState& path : paths_) {
    if (path.session_id == session_id) {
      path.session_id.clear();
    }
  }
}

LeaseStore::Stats LeaseStore::GetStats() const {
  Stats stats;
  stats.sessions = static_cast<int>(sessions_.size());
  stats.leases = static_cast<int>(lease_index_.size());
  stats.lease_requests_ok = lease_requests_ok_;
  stats.leases_granted = leases_granted_;
  stats.renewals_ok = renewals_ok_;
  stats.usage_reports_ok = usage_reports_ok_;
  stats.leases_released = leases_released_;
  stats.leases_expired = leases_expired_;
  for (const PathState& path : paths_) {
    PathStats out;
    out.path_id = PathIdOf(path.port);
    out.port = path.port;
    out.allocated = !path.session_id.empty();
    out.session_id = path.session_id;
    out.tx_bytes = path.tx_bytes;
    out.rx_bytes = path.rx_bytes;
    out.lost_packets = path.lost_packets;
    out.expected_packets = path.expected_packets;
    out.quota_overage_bytes = path.quota_overage_bytes;
    out.last_evicted_reason = path.last_evicted_reason;
    stats.paths.push_back(out);
    if (out.allocated) {
      ++stats.paths_allocated;
    }
    ++stats.paths_total;
  }
  return stats;
}

}  // namespace nearo
}  // namespace webrtc
