/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_STABILITY_H_
#define MODULES_MULTIPATH_PATH_STABILITY_H_

#include <string>
#include <vector>

#include "modules/multipath/path_types.h"

namespace webrtc {
namespace multipath {

struct StabilityConfig {
  // 20% loss is an acceptance condition, so loss alone below this margin does
  // not evict a path. Eviction looks for paths that are unstable relative to
  // the current active set, or that left the usable bandwidth band.
  double loss_margin = 0.10;
  // The loss rule waits for this many updates of the path's filtered loss:
  // the first measurement windows of a path are short and their noise would
  // evict a healthy path.
  int min_loss_ema_updates = 3;
  int rtt_jump_ms = 80;
  int jitter_limit_ms = 60;
};

struct StabilityResult {
  std::vector<PathDecision> kept;
  std::vector<PathDecision> evicted;
};

StabilityResult EvictUnstablePaths(const std::vector<PathMetrics>& active,
                                   const StabilityConfig& config = {});

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_STABILITY_H_
