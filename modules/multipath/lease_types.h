/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_LEASE_TYPES_H_
#define MODULES_MULTIPATH_LEASE_TYPES_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace webrtc {
namespace multipath {

// Data types of the control plane contract between the scheduling server
// and this client (docs/multipath-control-plane.md, section 4). Only the
// types and their validation live here: the wire encoding (JSON) and the
// HTTP binding are provided by the caller outside the module, next to the
// `LeaseServer` implementation.
//
// Expiry is carried as a relative `ttl_ms` everywhere. The server's
// `expires_at_ms` absolute stamp is deliberately not part of these types: a
// client scheduling renewal against a foreign clock breaks under clock
// skew, so the caller's own clock decides when a lease ends.

// What kind of pipe a leased path is. `endpoint` is opaque to this module:
// it only means something to the caller's endpoint binder, which turns it
// into a working `PathLink`.
enum class LeasePathKind {
  kRelay,
  kDirect,  // `endpoint` is empty; the endpoint is decided by ICE.
};

// Which end of a session this endpoint is. Both ends may lease; a
// receive-only endpoint simply gets a lease whose quotas do not matter to
// it.
enum class LeaseEndpointRole {
  kControlled,  // Sends the media.
  kController,  // Receives the media, sends the control input.
};

// One leased path of a lease response.
struct LeasedPath {
  std::string path_id;
  LeasePathKind kind = LeasePathKind::kRelay;
  std::string endpoint;
  // Hard send cap for this session on this pipe, kbps. A lease always
  // carries a positive one: 0 is the session's own "unconfigured" quota,
  // and a lease that wants a path silenced retires it instead of sending a
  // zero quota for it (a lease with a zero in it is rejected whole).
  int quota_kbps = 0;
  // Relative lifetime of the path's entry in the lease. Informational: the
  // client's expiry and grace math runs on `LeaseResponse::ttl_ms`.
  int64_t ttl_ms = 0;
};

struct LeaseRequest {
  // Identifies this endpoint's lease. Deliberately not `session_id`: that
  // name is taken by the wire frame discriminator of `MultipathSession`.
  std::string client_session_uuid;
  LeaseEndpointRole role = LeaseEndpointRole::kControlled;
  // How many candidates this endpoint wants.
  int want_paths = 20;
  // Optional placement hint.
  std::string region;
};

struct LeaseResponse {
  std::string lease_id;
  // Relative lifetime of the whole lease from the moment the client
  // received it. Renewal is scheduled inside this window.
  int64_t ttl_ms = 0;
  // Optional session level total of what all leased paths together may
  // carry, kbps. Absent: only the per path quotas bound.
  std::optional<int64_t> total_quota_kbps;
  std::vector<LeasedPath> paths;
};

// Why a lease response cannot be applied. Degenerate leases are rejected
// whole: the client keeps the caller's existing candidate list and applies
// no quota (the degradation rule).
enum class LeaseValidity {
  kValid,
  kEmptyPathList,     // The server has nothing for this endpoint.
  kEmptyPathId,
  kUnknownKind,
  kNegativeQuota,     // A quota below zero is a malformed lease.
  kAllZeroQuota,      // A quota of 0: a lease never carries one - silence is
                      // retirement, and 0 is the session's "unconfigured".
  kDuplicatePathId,
  kBadTtl,            // A lease that is already expired.
};

LeaseValidity ValidateLeaseResponse(const LeaseResponse& lease);

// The eviction causes of the usage contract. The controller's free-form
// eviction reasons map onto these (see `EvictionCauseFromString`); the
// usage report carries the string form (`EvictionCauseToString`).
enum class EvictionCause {
  kNone = 0,  // Not evicted in this window.
  kRttDiverged,
  kLossDiverged,
  kOveruse,
  kDegraded,      // The path left the usable bandwidth band.
  kUnreachable,   // Feedback died.
};

const char* EvictionCauseToString(EvictionCause cause);
// Maps a controller eviction reason string ("feedback lost", "rtt diverged
// from stable set", "sustained overload below 2 Mbps", ...) onto the
// contract. Unknown strings map to `kNone`, which the report renders as a
// missing reason.
EvictionCause EvictionCauseFromString(const std::string& reason);

// Per path usage of one reporting window. The byte and loss counters are
// deltas over the window, not cumulative values. `lost_packets` /
// `expected_packets` are outbound: what the peer's receive reports said
// about the packets this endpoint sent, not what this endpoint received
// (that loss is the peer's to report about its own sends).
struct UsagePathReport {
  std::string path_id;
  uint64_t tx_bytes = 0;
  uint64_t rx_bytes = 0;
  uint64_t lost_packets = 0;
  uint64_t expected_packets = 0;
  EvictionCause evicted_reason = EvictionCause::kNone;
  // Wire bytes that left while the path's token bucket was in debt, and
  // packets the stale frame valve dropped while the path was quota bound:
  // the server's evidence of how the quota treated this path.
  uint64_t quota_overage_bytes = 0;
};

// Cumulative counters of one path, as the usage tracker takes them. The
// session fills these from its wire stats, the controller snapshots and
// the scheduler path stats. `eviction_reason` is the path's last eviction
// reason, used only when the eviction counter advanced over the window.
struct UsageCounters {
  std::string path_id;
  uint64_t tx_bytes = 0;
  uint64_t rx_bytes = 0;
  // Cumulative receive accounting the peer reported for this path (its
  // `expected` / `received` of what we sent).
  uint64_t report_expected = 0;
  uint64_t report_received = 0;
  uint64_t evictions = 0;
  uint64_t quota_overage_bytes = 0;
  std::string eviction_reason;
};

// One usage report of the contract (section 4.4). The session builds
// everything but `lease_id`; the lease client stamps the lease the report
// belongs to.
struct UsageReport {
  std::string lease_id;
  int64_t window_ms = 0;
  std::vector<UsagePathReport> paths;
  // Stale frame valve drops of this window that happened while every
  // rate bearing path was quota bound.
  uint64_t quota_dropped_packets = 0;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_LEASE_TYPES_H_
