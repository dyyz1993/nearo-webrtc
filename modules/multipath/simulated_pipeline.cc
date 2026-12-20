/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/simulated_pipeline.h"

#include <sstream>
#include <string>
#include <vector>

#include "modules/multipath/path_selector.h"
#include "modules/multipath/path_stability.h"

namespace webrtc {
namespace multipath {
namespace {

class Lcg {
 public:
  explicit Lcg(uint32_t seed) : state_(seed == 0 ? 1 : seed) {}

  uint32_t Next() {
    state_ = state_ * 1664525u + 1013904223u;
    return state_;
  }

  int Range(int min_value, int max_value) {
    const uint32_t span = static_cast<uint32_t>(max_value - min_value + 1);
    return min_value + static_cast<int>(Next() % span);
  }

 private:
  uint32_t state_;
};

}  // namespace

PipelineSnapshot RunSimulatedPipeline(uint32_t seed) {
  Lcg rng(seed);
  PipelineSnapshot snapshot;
  for (int i = 0; i < kCandidatePathCount; ++i) {
    PathMetrics path;
    path.id = "path-" + std::to_string(i);
    // Two delay groups plus a few outliers, so selection has to prefer the
    // closer RTT window instead of mixing fast and slow paths.
    if (i < 12) {
      path.rtt_ms = rng.Range(48, 72);
    } else if (i < 18) {
      path.rtt_ms = rng.Range(140, 190);
    } else {
      path.rtt_ms = rng.Range(280, 360);
    }
    path.loss_ratio = rng.Range(0, 25) / 100.0;
    path.jitter_ms = rng.Range(2, 25);
    path.bandwidth_kbps = rng.Range(kMinPathBandwidthKbps, kMaxPathBandwidthKbps);
    path.feedback_alive = true;
    snapshot.candidates.push_back(path);
  }

  snapshot.selection = SelectPaths(snapshot.candidates);
  std::vector<PathMetrics> active;
  for (const PathDecision& decision : snapshot.selection.selected) {
    active.push_back(decision.metrics);
  }

  // Make two selected paths unstable so the eviction step has work to do.
  if (active.size() >= 2) {
    active[0].jitter_ms = 90;
    active[1].feedback_alive = false;
  }
  StabilityResult stability = EvictUnstablePaths(active);
  snapshot.active = stability.kept;
  snapshot.evicted = stability.evicted;

  std::vector<PathMetrics> stable;
  for (const PathDecision& decision : snapshot.active) {
    stable.push_back(decision.metrics);
  }
  snapshot.quality = ChooseQuality(stable);
  return snapshot;
}

std::string PipelineSnapshotJson(const PipelineSnapshot& snapshot) {
  std::ostringstream out;
  out << "{\n";
  out << "  \"candidate_count\": " << snapshot.candidates.size() << ",\n";
  out << "  \"selected_count\": " << snapshot.selection.selected.size() << ",\n";
  out << "  \"rtt_span_ms\": " << snapshot.selection.rtt_span_ms << ",\n";
  out << "  \"active_count\": " << snapshot.active.size() << ",\n";
  out << "  \"evicted_count\": " << snapshot.evicted.size() << ",\n";
  out << "  \"resolution\": \"" << ResolutionName(snapshot.quality.resolution)
      << "\",\n";
  out << "  \"bitrate_kbps\": " << snapshot.quality.bitrate_kbps << ",\n";
  out << "  \"usable_bandwidth_kbps\": "
      << snapshot.quality.usable_bandwidth_kbps << ",\n";
  out << "  \"selected\": [";
  for (size_t i = 0; i < snapshot.selection.selected.size(); ++i) {
    const PathMetrics& path = snapshot.selection.selected[i].metrics;
    if (i > 0) {
      out << ", ";
    }
    out << "{\"id\": \"" << path.id << "\", \"rtt_ms\": " << path.rtt_ms
        << ", \"loss_ratio\": " << path.loss_ratio
        << ", \"bandwidth_kbps\": " << path.bandwidth_kbps << "}";
  }
  out << "]\n}\n";
  return out.str();
}

}  // namespace multipath
}  // namespace webrtc
