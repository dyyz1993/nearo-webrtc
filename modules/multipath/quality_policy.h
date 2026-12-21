/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_QUALITY_POLICY_H_
#define MODULES_MULTIPATH_QUALITY_POLICY_H_

#include <optional>
#include <vector>

#include "api/units/timestamp.h"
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
// paths are known to share an upstream limit. `overhead_kbps` is what parity,
// retransmissions and probes take on the paths before video gets any.
// The 4K step's peak is capped at 40 Mbps, and that cap is a transmitted one:
// media, parity and retransmissions together, over any send window, keyframe
// included. Resolution moves between 1080p and 4K from the usable budget.
QualityTarget ChooseQuality(const std::vector<PathMetrics>& stable_paths,
                            int shared_bottleneck_kbps = 0,
                            int overhead_kbps = 0);

// Same decision for a bundle whose usable bandwidth is already known.
QualityTarget ChooseQualityForBandwidth(int usable_bandwidth_kbps,
                                        int overhead_kbps = 0);

// Bandwidth a resolution step needs in automatic mode, and the bitrate
// ceiling of each step. A step needs the media budget (80% of what is left
// after overhead) to reach the thresholds of `ChooseQuality`: 12 Mbps for
// 1440p and 25 Mbps for 4K.
int MinUsableKbpsFor(VideoResolution resolution);
// The bitrate ceiling of each step. 1080p and 1440p are encoder caps. The 4k
// value is the transmitted peak (`kMax4kPeakBitrateKbps`): an encoder that
// runs at it would transmit well past it once parity and retransmissions are
// added, so a 4k sender prices its overhead into the cap with
// `MediaKbpsForTransmittedPeak` before encoding.
int MaxBitrateKbpsFor(VideoResolution resolution);

// Encoder rate that keeps a transmitted peak at `transmitted_peak_kbps`: the
// wire also carries the parity and retransmission overhead, which
// `overhead_ratio` gives as a fraction of the media rate, so the encoder has
// to stay under transmitted_peak / (1 + overhead_ratio). A ratio of 0 or
// less prices in no overhead and returns the peak unchanged.
int MediaKbpsForTransmittedPeak(int transmitted_peak_kbps,
                                double overhead_ratio);

int ResolutionWidth(VideoResolution resolution);
int ResolutionHeight(VideoResolution resolution);

const char* ResolutionName(VideoResolution resolution);

struct QualityControllerConfig {
  // Automatic mode: the bandwidth for a higher step has to hold this long
  // before switching up, so a short probe spike does not cause a switch.
  int up_switch_dwell_ms = 200;
  // Switch down as soon as the bandwidth for the current step falls below
  // its threshold times this margin.
  double down_switch_margin = 0.80;
  // Manual mode: keep this resolution and only adapt the bitrate.
  std::optional<VideoResolution> fixed_resolution;
};

struct QualityChange {
  Timestamp at;
  VideoResolution from;
  VideoResolution to;
  int usable_kbps;
};

// Stateful "automatic mode": follows the usable bandwidth of the path set
// up and down the 1080p -> 1440p -> 4K steps with hysteresis.
class QualityController {
 public:
  explicit QualityController(QualityControllerConfig config = {});

  // Feeds the bandwidth the paths can carry right now.
  const QualityTarget& Update(int usable_kbps,
                              int overhead_kbps,
                              Timestamp now);

  const QualityTarget& target() const { return target_; }
  // True when more bandwidth would raise quality, which tells the path
  // controller to keep looking for spare capacity.
  bool bandwidth_limited() const { return bandwidth_limited_; }
  const std::vector<QualityChange>& changes() const { return changes_; }

 private:
  const QualityControllerConfig config_;
  VideoResolution resolution_ = VideoResolution::k1080p;
  QualityTarget target_;
  Timestamp higher_since_ = Timestamp::MinusInfinity();
  bool bandwidth_limited_ = true;
  std::vector<QualityChange> changes_;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_QUALITY_POLICY_H_
