/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_selector.h"

#include <algorithm>
#include <limits>
#include <vector>

namespace webrtc {
namespace multipath {
namespace {

double WindowLoss(const std::vector<PathMetrics>& sorted, int begin, int count) {
  double sum = 0.0;
  for (int i = 0; i < count; ++i) {
    sum += sorted[begin + i].loss_ratio;
  }
  return count == 0 ? 0.0 : sum / count;
}

}  // namespace

bool BandwidthInRange(int bandwidth_kbps) {
  return bandwidth_kbps >= kMinPathBandwidthKbps &&
         bandwidth_kbps <= kMaxPathBandwidthKbps;
}

SelectionResult SelectPaths(const std::vector<PathMetrics>& candidates,
                            int limit) {
  SelectionResult result;
  std::vector<PathMetrics> eligible;
  for (const PathMetrics& path : candidates) {
    if (!path.feedback_alive) {
      result.rejected.push_back(
          {path, PathState::kRejected, "no feedback"});
      continue;
    }
    if (!BandwidthInRange(path.bandwidth_kbps)) {
      result.rejected.push_back(
          {path, PathState::kRejected, "bandwidth outside 2-10 Mbps"});
      continue;
    }
    eligible.push_back(path);
  }

  if (eligible.empty() || limit <= 0) {
    return result;
  }

  std::sort(eligible.begin(), eligible.end(),
            [](const PathMetrics& a, const PathMetrics& b) {
              if (a.rtt_ms != b.rtt_ms) {
                return a.rtt_ms < b.rtt_ms;
              }
              if (a.loss_ratio != b.loss_ratio) {
                return a.loss_ratio < b.loss_ratio;
              }
              return a.id < b.id;
            });

  const int window = std::min(limit, static_cast<int>(eligible.size()));
  int best_begin = 0;
  int best_span = std::numeric_limits<int>::max();
  int best_rtt = std::numeric_limits<int>::max();
  double best_loss = std::numeric_limits<double>::max();
  for (int begin = 0; begin + window <= static_cast<int>(eligible.size());
       ++begin) {
    const int span =
        eligible[begin + window - 1].rtt_ms - eligible[begin].rtt_ms;
    const int avg_rtt =
        (eligible[begin].rtt_ms + eligible[begin + window - 1].rtt_ms) / 2;
    const double loss = WindowLoss(eligible, begin, window);
    const bool better =
        span < best_span ||
        (span == best_span && avg_rtt < best_rtt) ||
        (span == best_span && avg_rtt == best_rtt && loss < best_loss);
    if (better) {
      best_begin = begin;
      best_span = span;
      best_rtt = avg_rtt;
      best_loss = loss;
    }
  }

  std::vector<PathMetrics> chosen(
      eligible.begin() + best_begin, eligible.begin() + best_begin + window);
  std::sort(chosen.begin(), chosen.end(),
            [](const PathMetrics& a, const PathMetrics& b) {
              if (a.loss_ratio != b.loss_ratio) {
                return a.loss_ratio < b.loss_ratio;
              }
              if (a.rtt_ms != b.rtt_ms) {
                return a.rtt_ms < b.rtt_ms;
              }
              return a.bandwidth_kbps > b.bandwidth_kbps;
            });

  result.rtt_span_ms = best_span;
  for (const PathMetrics& path : chosen) {
    result.selected.push_back({path, PathState::kSelected, "selected"});
  }

  for (int i = 0; i < static_cast<int>(eligible.size()); ++i) {
    if (i >= best_begin && i < best_begin + window) {
      continue;
    }
    result.rejected.push_back(
        {eligible[i], PathState::kRejected, "outside closest RTT window"});
  }
  return result;
}

}  // namespace multipath
}  // namespace webrtc
