/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_POOL_H_
#define MODULES_MULTIPATH_PATH_POOL_H_

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "api/units/timestamp.h"
#include "modules/multipath/lease_client.h"
#include "modules/multipath/lease_types.h"

namespace webrtc {
namespace multipath {

// Applies leases to one endpoint of a session: injects the leased paths as
// candidates, keeps their quotas current, and retires the ones a lease
// dropped - without ever touching the candidates the caller added itself.
//
// Expiry never deletes a path (there is no such interface, and the
// controller's eviction cooldown means "this path misbehaved", which a
// lease does not say). A path that left the lease keeps carrying media for
// a grace period equal to the remaining TTL of the lease it belonged to,
// then is retired: quota 0 and a retired flag that blocks handshake
// restarts and selection, with the path staying in the controller.
class PathPool : public LeaseHandler {
 public:
  // Turns a leased endpoint into a working transport. The module cannot do
  // this - what "1.2.3.4:3478" means is the caller's knowledge - so the
  // caller provides the seam, the same way it provides the `PathLink`
  // itself. Called once per path that is new to the session, on the
  // session queue. Returns false when the endpoint cannot be used; the
  // path is skipped and the rest of the lease still applies.
  using EndpointBinder = std::function<bool(const LeasedPath& path)>;

  // What the pool needs from the session. Implemented by
  // `MultipathSession`; the tests use a recorder. Everything runs on the
  // session queue.
  class Sink {
   public:
    virtual ~Sink() = default;
    // True when a candidate with this id already exists (the caller added
    // one). A lease re-using such an id is rejected: `PathLink` is keyed
    // by id, so a colliding id would silently send to the wrong transport.
    virtual bool HasPath(const std::string& path_id) const = 0;
    // Adds a leased path as a candidate with its quota and starts its
    // handshake if the session is running.
    virtual void AddLeasedCandidate(const LeasedPath& path) = 0;
    // A path this pool leased before, coming back in a new lease: clear
    // the retired flag and set it up again.
    virtual void ReviveLeasedCandidate(const LeasedPath& path) = 0;
    virtual void SetPathQuota(const std::string& path_id, int quota_kbps) = 0;
    // Session level total of what all leased paths together may carry;
    // 0 = no total cap.
    virtual void SetTotalQuotaKbps(int quota_kbps) = 0;
    // Quota 0 + retired: no handshake restarts, not selectable, path kept.
    virtual void RetirePath(const std::string& path_id) = 0;
    // Builds one usage window from the session counters, lease id left
    // empty (the lease client stamps it).
    virtual std::optional<UsageReport> CollectUsage(int64_t window_ms) = 0;
  };

  struct Config {
    EndpointBinder bind;
  };

  PathPool(Config config, Sink* sink);

  // LeaseHandler:
  bool OnLease(const LeaseResponse& lease, Timestamp now) override;
  void OnLeaseExpired(Timestamp now) override;
  std::optional<UsageReport> OnUsageDue(int64_t window_ms,
                                        Timestamp now) override;

  // Retires the paths whose grace period ran out. Driven by the same tick
  // loop as the lease client.
  void Tick(Timestamp now);

  // Paths this pool has leased, with their current state.
  struct LeasedPathState {
    int quota_kbps = 0;
    bool retired = false;
    // When the path's grace ran out; infinity while it is in the lease.
    Timestamp grace_until = Timestamp::MinusInfinity();
  };
  const std::map<std::string, LeasedPathState>& leased_paths() const {
    return leased_;
  }
  bool has_lease() const { return !lease_id_.empty(); }

 private:
  void RetireAll(Timestamp now);

  const Config config_;
  Sink* const sink_;
  std::string lease_id_;
  Timestamp lease_expiry_at_ = Timestamp::MinusInfinity();
  std::map<std::string, LeasedPathState> leased_;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_POOL_H_
