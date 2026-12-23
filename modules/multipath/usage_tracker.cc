/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/usage_tracker.h"

#include <utility>

namespace webrtc {
namespace multipath {
namespace {

uint64_t DeltaOrZero(uint64_t now, uint64_t before) {
  return now >= before ? now - before : 0;
}

}  // namespace

UsageReport UsageTracker::TakeWindow(
    int64_t window_ms,
    const std::vector<UsageCounters>& current,
    uint64_t cumulative_quota_dropped) {
  UsageReport report;
  report.window_ms = window_ms;
  report.paths.reserve(current.size());

  // The bundle level quota drop counter is diffed like the per path ones.
  const auto quota_it = baselines_.find(std::string());
  const uint64_t quota_before =
      quota_it != baselines_.end() ? quota_it->second.quota_dropped_packets : 0;
  if (cumulative_quota_dropped >= quota_before) {
    report.quota_dropped_packets = cumulative_quota_dropped - quota_before;
  }

  for (const UsageCounters& now : current) {
    const auto it = baselines_.find(now.path_id);
    const UsageCounters before =
        it != baselines_.end() ? it->second.counters : UsageCounters();

    UsagePathReport path;
    path.path_id = now.path_id;
    path.tx_bytes = DeltaOrZero(now.tx_bytes, before.tx_bytes);
    path.rx_bytes = DeltaOrZero(now.rx_bytes, before.rx_bytes);
    path.quota_overage_bytes =
        DeltaOrZero(now.quota_overage_bytes, before.quota_overage_bytes);
    // Outbound loss: the peer's receive accounting of what we sent. A
    // counter that went backwards means the peer restarted its accounting
    // for this path; re-baseline and report nothing for it this window.
    if (now.report_expected >= before.report_expected &&
        now.report_received >= before.report_received) {
      const uint64_t expected =
          now.report_expected - before.report_expected;
      const uint64_t received =
          now.report_received - before.report_received;
      path.expected_packets = expected;
      path.lost_packets = expected > received ? expected - received : 0;
    }
    // Evictions are cumulative too: an advance of the counter is the
    // window's eviction, and its reason is the one the controller wrote.
    if (now.evictions > before.evictions) {
      path.evicted_reason = EvictionCauseFromString(now.eviction_reason);
    }
    report.paths.push_back(std::move(path));

    Baseline& baseline = baselines_[now.path_id];
    baseline.counters = now;
  }
  baselines_[std::string()].quota_dropped_packets = cumulative_quota_dropped;
  return report;
}

void UsageTracker::Reset() {
  baselines_.clear();
}

}  // namespace multipath
}  // namespace webrtc
