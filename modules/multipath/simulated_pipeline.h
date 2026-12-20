/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_SIMULATED_PIPELINE_H_
#define MODULES_MULTIPATH_SIMULATED_PIPELINE_H_

#include <cstdint>
#include <string>
#include <vector>

#include "modules/multipath/path_types.h"
#include "modules/multipath/quality_policy.h"

namespace webrtc {
namespace multipath {

struct PipelineSnapshot {
  std::vector<PathMetrics> candidates;
  SelectionResult selection;
  std::vector<PathDecision> active;
  std::vector<PathDecision> evicted;
  QualityTarget quality;
};

// Builds a deterministic candidate pool of about 20 paths, selects 10, then
// applies one instability round and recomputes quality.
PipelineSnapshot RunSimulatedPipeline(uint32_t seed);

std::string PipelineSnapshotJson(const PipelineSnapshot& snapshot);

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_SIMULATED_PIPELINE_H_
