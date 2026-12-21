/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_selector.h"

#include <algorithm>
#include <limits>
#include <tuple>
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
                            const SelectionOptions& options) {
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

  const int limit = options.limit;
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

  bool use_preferred = options.preferred_id.has_value();
  if (use_preferred) {
    use_preferred = std::any_of(
        eligible.begin(), eligible.end(), [&](const PathMetrics& path) {
          return path.id == *options.preferred_id;
        });
  }

  const int window = std::min(limit, static_cast<int>(eligible.size()));
  int best_begin = 0;
  int best_span = std::numeric_limits<int>::max();
  int best_rtt = std::numeric_limits<int>::max();
  double best_loss = std::numeric_limits<double>::max();
  for (int begin = 0; begin + window <= static_cast<int>(eligible.size());
       ++begin) {
    if (use_preferred) {
      const bool contains_preferred = std::any_of(
          eligible.begin() + begin, eligible.begin() + begin + window,
          [&](const PathMetrics& path) {
            return path.id == *options.preferred_id;
          });
      if (!contains_preferred) {
        continue;
      }
    }
    const int span =
        eligible[begin + window - 1].rtt_ms - eligible[begin].rtt_ms;
    const int avg_rtt =
        (eligible[begin].rtt_ms + eligible[begin + window - 1].rtt_ms) / 2;
    const double loss = WindowLoss(eligible, begin, window);
    if (span < best_span ||
        (span == best_span && avg_rtt < best_rtt) ||
        (span == best_span && avg_rtt == best_rtt && loss < best_loss)) {
      best_begin = begin;
      best_span = span;
      best_rtt = avg_rtt;
      best_loss = loss;
    }
  }

  // Keep the paths that are already active when their window is about as
  // tight as the best one. Only measurement noise separates the two, so
  // the window that keeps the most active paths wins; among equals the
  // tightest window still does.
  const auto window_key = [&](int begin) {
    return std::make_tuple(
        eligible[begin + window - 1].rtt_ms - eligible[begin].rtt_ms,
        (eligible[begin].rtt_ms + eligible[begin + window - 1].rtt_ms) / 2,
        WindowLoss(eligible, begin, window));
  };
  int chosen_begin = best_begin;
  int best_overlap = -1;
  for (int begin = 0; begin + window <= static_cast<int>(eligible.size());
       ++begin) {
    if (std::get<0>(window_key(begin)) >
        best_span + std::max(0, options.rtt_stickiness_ms)) {
      continue;
    }
    if (use_preferred) {
      const bool contains_preferred = std::any_of(
          eligible.begin() + begin, eligible.begin() + begin + window,
          [&](const PathMetrics& path) {
            return path.id == *options.preferred_id;
          });
      if (!contains_preferred) {
        continue;
      }
    }
    int overlap = 0;
    for (int i = 0; i < window; ++i) {
      if (std::find(options.current_ids.begin(), options.current_ids.end(),
                    eligible[begin + i].id) != options.current_ids.end()) {
        ++overlap;
      }
    }
    if (overlap > best_overlap ||
        (overlap == best_overlap &&
         window_key(begin) < window_key(chosen_begin))) {
      best_overlap = overlap;
      chosen_begin = begin;
    }
  }

  std::vector<PathMetrics> chosen(
      eligible.begin() + chosen_begin,
      eligible.begin() + chosen_begin + window);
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

  // The span of the set that was picked: when stickiness moved the window
  // away from the tightest one, this is what the active set really spans.
  result.rtt_span_ms =
      eligible[chosen_begin + window - 1].rtt_ms - eligible[chosen_begin].rtt_ms;
  for (const PathMetrics& path : chosen) {
    result.selected.push_back({path, PathState::kSelected, "selected"});
  }

  for (int i = 0; i < static_cast<int>(eligible.size()); ++i) {
    if (i >= chosen_begin && i < chosen_begin + window) {
      continue;
    }
    result.rejected.push_back(
        {eligible[i], PathState::kRejected, "outside closest RTT window"});
  }
  return result;
}

SelectionResult SelectPaths(const std::vector<PathMetrics>& candidates,
                            int limit) {
  SelectionOptions options;
  options.limit = limit;
  return SelectPaths(candidates, options);
}

}  // namespace multipath
}  // namespace webrtc
