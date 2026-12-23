/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/lease_types.h"

#include <set>

namespace webrtc {
namespace multipath {

LeaseValidity ValidateLeaseResponse(const LeaseResponse& lease) {
  // An empty path list is not an error of the wire format but a lease with
  // nothing in it; honored strictly it would silence a live session, so it
  // is rejected like any other degenerate lease and the caller's existing
  // candidates carry the media.
  if (lease.paths.empty()) {
    return LeaseValidity::kEmptyPathList;
  }
  if (lease.lease_id.empty() || lease.ttl_ms <= 0) {
    return LeaseValidity::kBadTtl;
  }
  std::set<std::string> ids;
  for (const LeasedPath& path : lease.paths) {
    if (path.path_id.empty()) {
      return LeaseValidity::kEmptyPathId;
    }
    if (path.kind != LeasePathKind::kRelay &&
        path.kind != LeasePathKind::kDirect) {
      return LeaseValidity::kUnknownKind;
    }
    if (path.quota_kbps < 0) {
      return LeaseValidity::kNegativeQuota;
    }
    // A lease never carries a zero quota: 0 is the session's "unconfigured"
    // meaning, and a lease that wants a path silenced retires it instead.
    // Honoring a zero here would uncap the path the lease meant to bound,
    // so the lease is rejected whole.
    if (path.quota_kbps == 0) {
      return LeaseValidity::kAllZeroQuota;
    }
    if (!ids.insert(path.path_id).second) {
      return LeaseValidity::kDuplicatePathId;
    }
  }
  return LeaseValidity::kValid;
}

const char* EvictionCauseToString(EvictionCause cause) {
  switch (cause) {
    case EvictionCause::kNone:
      return "";
    case EvictionCause::kRttDiverged:
      return "rtt_diverged";
    case EvictionCause::kLossDiverged:
      return "loss_diverged";
    case EvictionCause::kOveruse:
      return "overuse";
    case EvictionCause::kDegraded:
      return "degraded";
    case EvictionCause::kUnreachable:
      return "unreachable";
  }
  return "";
}

EvictionCause EvictionCauseFromString(const std::string& reason) {
  // The reason strings the controller writes (path_stability.cc,
  // path_controller.cc). An unknown string is reported as no reason rather
  // than as a wrong one.
  if (reason.rfind("rtt diverged", 0) == 0 ||
      reason.rfind("jitter above limit", 0) == 0) {
    return EvictionCause::kRttDiverged;
  }
  if (reason.rfind("loss diverged", 0) == 0) {
    return EvictionCause::kLossDiverged;
  }
  if (reason.rfind("sustained overload", 0) == 0) {
    return EvictionCause::kOveruse;
  }
  if (reason.rfind("bandwidth left", 0) == 0) {
    return EvictionCause::kDegraded;
  }
  if (reason.rfind("feedback lost", 0) == 0) {
    return EvictionCause::kUnreachable;
  }
  return EvictionCause::kNone;
}

}  // namespace multipath
}  // namespace webrtc
