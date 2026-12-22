/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_LEASE_CLIENT_H_
#define MODULES_MULTIPATH_LEASE_CLIENT_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>

#include "api/units/timestamp.h"
#include "modules/multipath/lease_server.h"
#include "modules/multipath/lease_types.h"

namespace webrtc {
namespace multipath {

// What the lease client tells the session side about its lease. Implemented
// by `PathPool`, which applies leases to the session; the tests use a
// recorder. All calls happen inside `LeaseClient::Tick`, on the thread the
// caller drives it from - which should be the session queue, so that the
// pool can apply the lease in place.
class LeaseHandler {
 public:
  virtual ~LeaseHandler() = default;
  // A validated lease arrived (fresh or renewed). Returns false when the
  // session side rejects it (degenerate content, or a path id that
  // collides with an existing candidate); the client treats that like a
  // failed request and backs off.
  virtual bool OnLease(const LeaseResponse& lease, Timestamp now) = 0;
  // The lease could not be kept (expired unrenewed, or the server lost it):
  // retire the paths it brought, keeping the caller's own candidates.
  virtual void OnLeaseExpired(Timestamp now) = 0;
  // A usage report is due. The handler builds it from the session
  // counters; `std::nullopt` skips this window.
  virtual std::optional<UsageReport> OnUsageDue(int64_t window_ms,
                                                Timestamp now) = 0;
};

struct LeaseClientConfig {
  std::string client_session_uuid;
  LeaseEndpointRole role = LeaseEndpointRole::kControlled;
  int want_paths = 20;
  std::string region;
  // Renew this far into the lease's TTL (relative clock, never the
  // server's absolute `expires_at_ms`).
  double renewal_fraction = 0.8;
  // One usage report per interval.
  int usage_interval_ms = 10000;
  // Samples held while the server is down, retried when it answers again.
  // Bounded: once full, the oldest window is dropped (latest wins).
  size_t usage_cache_limit = 6;
  // Exponential backoff with jitter after a failed request or renewal.
  int request_retry_base_ms = 500;
  int request_retry_max_ms = 30000;
  int renew_retry_base_ms = 500;
  int renew_retry_max_ms = 30000;
  // Seed of the backoff jitter; a fixed seed keeps tests deterministic.
  uint32_t jitter_seed = 7;
};

// Client side of the control plane: requests a lease for this session
// endpoint, applies it through the handler, renews it inside the TTL,
// reports usage every interval and releases it on stop.
//
// The client is passive: the caller drives `Tick(now)` with its own clock
// (a few times a second is plenty - nothing inside is tick accurate) and
// decides the threading. Every decision is a plain function of `now`, so a
// simulated clock reproduces a run exactly.
//
// Degradation: while the server is unreachable the client does nothing but
// back off - the session keeps the caller's existing candidate list and
// applies no quota, which is exactly the behavior of a session without a
// control plane.
class LeaseClient {
 public:
  LeaseClient(LeaseClientConfig config,
              LeaseServer* server,
              LeaseHandler* handler);

  // Asks for the first lease. `Tick` does the rest.
  void Start(Timestamp now);
  // Runs what is due at `now`: request, renewal, expiry, usage report.
  void Tick(Timestamp now);
  // Normal teardown: releases the lease fire and forget, clears all timers.
  // Never blocks on the release.
  void Stop(Timestamp now);

  bool has_lease() const { return !lease_id_.empty(); }
  const std::string& lease_id() const { return lease_id_; }
  // When the next lease request attempt is due, for tests and logging.
  std::optional<Timestamp> next_attempt_at() const { return next_attempt_at_; }
  size_t usage_cache_size() const { return usage_cache_.size(); }
  int request_attempts() const { return request_attempts_; }
  int renew_attempts() const { return renew_attempts_; }

 private:
  // Which action `Tick` has to run when the lease is held.
  enum class Phase {
    kIdle,         // No lease; (re)requesting on the backoff schedule.
    kActive,       // Lease held.
  };

  void TryRequest(Timestamp now);
  void TryRenew(Timestamp now);
  void SendDueUsage(Timestamp now);
  void ScheduleRetry(Timestamp now, int base_ms, int max_ms);
  Timestamp NextRetryAt(Timestamp now, int base_ms, int max_ms);
  int64_t JitteredShift(int64_t delay_ms);

  LeaseClientConfig config_;
  LeaseServer* const server_;
  LeaseHandler* const handler_;

  Phase phase_ = Phase::kIdle;
  std::string lease_id_;
  Timestamp lease_expiry_at_ = Timestamp::MinusInfinity();
  Timestamp next_attempt_at_ = Timestamp::MinusInfinity();
  int request_attempts_ = 0;
  int renew_attempts_ = 0;
  // Failures of the loop that is currently backing off; resets on success.
  int retry_shift_ = 0;
  Timestamp usage_due_at_ = Timestamp::MinusInfinity();
  // Reports the server did not accept yet, oldest first.
  std::deque<UsageReport> usage_cache_;
  std::optional<uint32_t> jitter_state_;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_LEASE_CLIENT_H_
