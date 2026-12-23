/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_pool.h"

#include <utility>

#include "rtc_base/checks.h"

namespace webrtc {
namespace multipath {

PathPool::PathPool(Config config, Sink* sink)
    : config_(std::move(config)), sink_(sink) {
  RTC_DCHECK(sink_);
}

bool PathPool::OnLease(const LeaseResponse& lease, Timestamp now) {
  // Degenerate leases are rejected whole. The client degrades on a false
  // return: the caller's existing candidates stay, no quota is applied.
  if (ValidateLeaseResponse(lease) != LeaseValidity::kValid) {
    return false;
  }
  // A leased id that collides with a candidate the caller added would
  // silently route media into the wrong transport (`PathLink` is keyed by
  // id); reject the lease rather than guess.
  std::vector<std::string> stale;
  for (const auto& [id, state] : leased_) {
    (void)state;
    bool still_there = false;
    for (const LeasedPath& path : lease.paths) {
      if (path.path_id == id) {
        still_there = true;
        break;
      }
    }
    if (!still_there) {
      stale.push_back(id);
    }
  }
  for (const LeasedPath& path : lease.paths) {
    const bool ours = leased_.count(path.path_id) > 0;
    if (!ours && sink_->HasPath(path.path_id)) {
      return false;
    }
  }

  // New paths: bind the endpoint through the caller's seam, then add the
  // candidate with its quota. A path that cannot be bound is skipped - a
  // candidate without a working link would only produce handshake chatter.
  for (const LeasedPath& path : lease.paths) {
    if (leased_.count(path.path_id) == 0) {
      if (config_.bind && !config_.bind(path)) {
        continue;
      }
      sink_->AddLeasedCandidate(path);
    }
  }

  // Quotas of the paths that are already in: renewal may adjust them, and
  // a path this pool retired earlier comes back as itself again.
  for (const LeasedPath& path : lease.paths) {
    const auto it = leased_.find(path.path_id);
    if (it == leased_.end()) {
      continue;
    }
    if (it->second.retired) {
      sink_->ReviveLeasedCandidate(path);
    } else if (it->second.quota_kbps != path.quota_kbps) {
      sink_->SetPathQuota(path.path_id, path.quota_kbps);
    }
  }

  // Paths the lease dropped keep carrying media for the rest of the lease
  // they belonged to (grace = remaining TTL), then are retired by `Tick`.
  const Timestamp grace_until =
      lease_expiry_at_.IsFinite() ? lease_expiry_at_ : now;
  for (const std::string& id : stale) {
    leased_[id].grace_until = grace_until;
  }

  // Bookkeeping of the paths the lease carries now.
  for (const LeasedPath& path : lease.paths) {
    LeasedPathState& state = leased_[path.path_id];
    state.quota_kbps = path.quota_kbps;
    state.retired = false;
    state.grace_until = Timestamp::MinusInfinity();
  }
  // The lease replaces the previous one: a renewal that stops carrying a
  // session level total releases it.
  sink_->SetTotalQuotaKbps(lease.total_quota_kbps.has_value()
                               ? static_cast<int>(*lease.total_quota_kbps)
                               : 0);
  lease_id_ = lease.lease_id;
  lease_expiry_at_ = now + TimeDelta::Millis(lease.ttl_ms);
  return true;
}

void PathPool::OnLeaseExpired(Timestamp now) {
  // The lease ran out without a renewal (or the server lost it): the
  // remaining TTL - and with it the grace - is over, so every path it
  // brought is retired at once. The caller's own candidates are not in
  // `leased_` and stay untouched.
  RetireAll(now);
  sink_->SetTotalQuotaKbps(0);
  lease_id_.clear();
  lease_expiry_at_ = Timestamp::MinusInfinity();
}

std::optional<UsageReport> PathPool::OnUsageDue(int64_t window_ms,
                                                Timestamp /*now*/) {
  return sink_->CollectUsage(window_ms);
}

void PathPool::Tick(Timestamp now) {
  for (auto& [id, state] : leased_) {
    if (!state.retired && state.grace_until.IsFinite() &&
        now >= state.grace_until) {
      sink_->RetirePath(id);
      state.retired = true;
      state.quota_kbps = 0;
      state.grace_until = Timestamp::MinusInfinity();
    }
  }
}

void PathPool::RetireAll(Timestamp /*now*/) {
  for (auto& [id, state] : leased_) {
    if (!state.retired) {
      sink_->RetirePath(id);
      state.retired = true;
      state.quota_kbps = 0;
      state.grace_until = Timestamp::MinusInfinity();
    }
  }
}

}  // namespace multipath
}  // namespace webrtc
