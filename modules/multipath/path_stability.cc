/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_stability.h"

#include <algorithm>
#include <string>
#include <vector>

#include "modules/multipath/path_selector.h"

namespace webrtc {
namespace multipath {
namespace {

double MedianLoss(std::vector<double> values) {
  if (values.empty()) {
    return 0.0;
  }
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

int MedianRtt(std::vector<int> values) {
  if (values.empty()) {
    return 0;
  }
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

}  // namespace

StabilityResult EvictUnstablePaths(const std::vector<PathMetrics>& active,
                                   const StabilityConfig& config) {
  StabilityResult result;
  std::vector<double> losses;
  std::vector<int> rtts;
  for (const PathMetrics& path : active) {
    if (path.feedback_alive) {
      losses.push_back(path.loss_ratio);
      rtts.push_back(path.rtt_ms);
    }
  }
  const double median_loss = MedianLoss(losses);
  const int median_rtt = MedianRtt(rtts);

  for (const PathMetrics& path : active) {
    std::string reason;
    if (!path.feedback_alive) {
      reason = "feedback lost";
    } else if (!BandwidthInRange(path.bandwidth_kbps)) {
      reason = "bandwidth left 2-10 Mbps";
    } else if (path.jitter_ms > config.jitter_limit_ms) {
      reason = "jitter above limit";
    } else if (path.rtt_ms - median_rtt > config.rtt_jump_ms) {
      reason = "rtt diverged from stable set";
    } else if (path.loss_ema_updates >= config.min_loss_ema_updates &&
               path.loss_ratio > median_loss + config.loss_margin) {
      reason = "loss diverged from stable set";
    }

    if (reason.empty()) {
      result.kept.push_back({path, PathState::kActive, "stable"});
    } else {
      result.evicted.push_back({path, PathState::kUnstable, reason});
    }
  }
  return result;
}

}  // namespace multipath
}  // namespace webrtc
