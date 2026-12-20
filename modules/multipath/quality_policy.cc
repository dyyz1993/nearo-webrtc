/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/quality_policy.h"

#include <algorithm>

namespace webrtc {
namespace multipath {

QualityTarget ChooseQuality(const std::vector<PathMetrics>& stable_paths,
                            int shared_bottleneck_kbps) {
  int sum_kbps = 0;
  for (const PathMetrics& path : stable_paths) {
    sum_kbps += std::max(0, path.bandwidth_kbps);
  }
  int usable = sum_kbps;
  if (shared_bottleneck_kbps > 0) {
    usable = std::min(usable, shared_bottleneck_kbps);
  }

  QualityTarget target;
  target.usable_bandwidth_kbps = usable;
  // Leave headroom for FEC, RTX, and control traffic.
  const int media_budget = usable * 8 / 10;
  if (media_budget >= 25000) {
    target.resolution = VideoResolution::k4k;
    target.bitrate_kbps = std::min(media_budget, kMax4kPeakBitrateKbps);
  } else if (media_budget >= 12000) {
    target.resolution = VideoResolution::k1440p;
    target.bitrate_kbps = media_budget;
  } else {
    target.resolution = VideoResolution::k1080p;
    target.bitrate_kbps = std::max(0, media_budget);
  }
  if (target.resolution == VideoResolution::k4k) {
    target.bitrate_kbps = std::min(target.bitrate_kbps, kMax4kPeakBitrateKbps);
  }
  return target;
}

const char* ResolutionName(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k1080p:
      return "1080p";
    case VideoResolution::k1440p:
      return "1440p";
    case VideoResolution::k4k:
      return "4k";
  }
  return "unknown";
}

}  // namespace multipath
}  // namespace webrtc
