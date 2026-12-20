/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_QUALITY_POLICY_H_
#define MODULES_MULTIPATH_QUALITY_POLICY_H_

#include <vector>

#include "modules/multipath/path_types.h"

namespace webrtc {
namespace multipath {

enum class VideoResolution {
  k1080p,
  k1440p,
  k4k,
};

struct QualityTarget {
  VideoResolution resolution = VideoResolution::k1080p;
  int bitrate_kbps = 0;
  int usable_bandwidth_kbps = 0;
};

// Sums stable path bandwidth, then applies the shared-bottleneck cap when the
// paths are known to share an upstream limit. 4K peak bitrate is capped at
// 40 Mbps. Resolution moves between 1080p and 4K from the usable budget.
QualityTarget ChooseQuality(const std::vector<PathMetrics>& stable_paths,
                            int shared_bottleneck_kbps = 0);

const char* ResolutionName(VideoResolution resolution);

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_QUALITY_POLICY_H_
