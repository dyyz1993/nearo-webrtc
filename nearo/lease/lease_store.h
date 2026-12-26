/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_LEASE_LEASE_STORE_H_
#define NEARO_LEASE_LEASE_STORE_H_

#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace webrtc {
namespace nearo {

// The bookkeeping of the control plane, with no sockets in it: allocation
// of the relay paths, the pairing of the two endpoints of a session, lease
// lifetime and the usage accumulation. One lease per session - both
// endpoint roles of a session get the same lease and the same path set, so
// the candidate lists of the two ends match.
//
// Single threaded by construction: the server's event loop calls it, the
// unit tests call it directly.
class LeaseStore {
 public:
  struct Config {
    int path_quota_kbps = 10000;
    int64_t lease_ttl_ms = 30000;
    int max_sessions = 1000;
    // Inclusive port range of the relay paths; one path per port.
    int relay_port_min = 40000;
    int relay_port_max = 40031;
    // Address written into the lease's endpoint field.
    std::string relay_endpoint = "127.0.0.1";
  };

  // One leased path as the wire sees it.
  struct LeasedPath {
    std::string path_id;
    std::string endpoint;  // ip:port
    int quota_kbps = 0;
    int64_t ttl_ms = 0;
  };

  struct Lease {
    std::string lease_id;
    std::string session_id;
    std::string region;
    int64_t expires_at_ms = 0;
    std::vector<LeasedPath> paths;
    int64_t total_quota_kbps = 0;
  };

  enum class CallResult {
    kOk,
    kBadRequest,   // Malformed input: 400.
    kAtCapacity,   // No free session slot: 503.
    kNotFound,     // Unknown or expired lease: 404.
  };

  struct UsagePath {
    std::string path_id;
    uint64_t tx_bytes = 0;
    uint64_t rx_bytes = 0;
    uint64_t lost_packets = 0;
    uint64_t expected_packets = 0;
    uint64_t quota_overage_bytes = 0;
    std::string evicted_reason;
  };

  explicit LeaseStore(Config config);

  // `role` distinguishes which end is calling; both ends of a session get
  // the same lease. A repeated request of either role returns the existing
  // lease unchanged. `now_ms` is the server's monotonic-ish wall clock.
  CallResult RequestLease(const std::string& session_id,
                          const std::string& role,
                          int want,
                          const std::string& region,
                          int64_t now_ms,
                          Lease* out);
  CallResult RenewLease(const std::string& lease_id,
                        int64_t now_ms,
                        Lease* out);
  // True when the lease existed (idempotent delete: a second call is
  // still a successful teardown).
  bool ReleaseLease(const std::string& lease_id);
  // Accumulates one window of per path usage into the lease's counters.
  // False when the lease is gone.
  bool ReportUsage(const std::string& lease_id,
                   const std::vector<UsagePath>& paths,
                   int64_t now_ms);

  // Frees every lease past its expiry.
  void SweepExpired(int64_t now_ms);

  bool HasLease(const std::string& lease_id) const;
  std::optional<Lease> LeaseOfSession(const std::string& session_id) const;

  struct PathStats {
    std::string path_id;
    int port = 0;
    bool allocated = false;
    std::string session_id;
    uint64_t tx_bytes = 0;
    uint64_t rx_bytes = 0;
    uint64_t lost_packets = 0;
    uint64_t expected_packets = 0;
    uint64_t quota_overage_bytes = 0;
    std::string last_evicted_reason;
  };

  struct Stats {
    int sessions = 0;
    int leases = 0;
    int paths_total = 0;
    int paths_allocated = 0;
    // Lifecycle counters, cumulative since the store was built. One
    // session is one lease that both endpoint roles share: a request
    // answered out of the existing lease raises `lease_requests_ok` but
    // not `leases_granted`, a release counts once, and a swept expiry
    // counts as expired (a release after it is idempotent and counts
    // nothing).
    int64_t lease_requests_ok = 0;
    int64_t leases_granted = 0;
    int64_t renewals_ok = 0;
    int64_t usage_reports_ok = 0;
    int64_t leases_released = 0;
    int64_t leases_expired = 0;
    std::vector<PathStats> paths;
  };
  Stats GetStats() const;

  int port_count() const {
    return config_.relay_port_max - config_.relay_port_min + 1;
  }

 private:
  struct PathState {
    int port = 0;
    // Empty when the path is free.
    std::string session_id;
    uint64_t tx_bytes = 0;
    uint64_t rx_bytes = 0;
    uint64_t lost_packets = 0;
    uint64_t expected_packets = 0;
    uint64_t quota_overage_bytes = 0;
    std::string last_evicted_reason;
  };

  struct SessionState {
    std::string session_id;
    std::string region;
    std::string lease_id;
    int64_t expires_at_ms = 0;
  };

  // Frees the ports of `session_id` and drops its lease. The caller has
  // already removed the maps' entries.
  void FreePathsOf(const std::string& session_id);
  // "relay-<port>", the path id the leases and the usage reports use.
  static std::string PathIdOf(int port);
  // The wire view of a session that exists.
  Lease BuildLeaseView(const std::string& session_id, int64_t now_ms) const;
  std::string NewLeaseId();

  const Config config_;
  std::vector<PathState> paths_;
  std::map<std::string, SessionState> sessions_;   // by session id
  std::map<std::string, std::string> lease_index_;  // lease id -> session id
  std::mt19937 rng_;
  // Lifecycle counters, mirrored out through `Stats`.
  int64_t lease_requests_ok_ = 0;
  int64_t leases_granted_ = 0;
  int64_t renewals_ok_ = 0;
  int64_t usage_reports_ok_ = 0;
  int64_t leases_released_ = 0;
  int64_t leases_expired_ = 0;
};

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_LEASE_LEASE_STORE_H_
