/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_USAGE_TRACKER_H_
#define MODULES_MULTIPATH_USAGE_TRACKER_H_

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "modules/multipath/lease_types.h"

namespace webrtc {
namespace multipath {

// Turns the cumulative per path counters of the session into the per window
// usage the contract reports. The session hands it the current counters
// once per reporting interval; the tracker diffs them against the previous
// window and remembers them as the next baseline.
//
// All the counters the report needs are deltas (design section 4.4), and
// two of them only exist as cumulative values: the eviction count and the
// peer's receive accounting. Reporting the cumulative value would re-count
// old evictions every window for the life of the session.
class UsageTracker {
 public:
  // Diffs `current` against the remembered baseline (zero for a path seen
  // for the first time), fills the report and stores `current` as the next
  // baseline. `cumulative_quota_dropped` is diffed the same way. A counter
  // that went backwards (the peer restarted its accounting for a path) is
  // re-baselined and contributes nothing to this window.
  UsageReport TakeWindow(int64_t window_ms,
                         const std::vector<UsageCounters>& current,
                         uint64_t cumulative_quota_dropped);

  void Reset();

 private:
  struct Baseline {
    UsageCounters counters;
    uint64_t quota_dropped_packets = 0;
  };
  std::map<std::string, Baseline> baselines_;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_USAGE_TRACKER_H_
