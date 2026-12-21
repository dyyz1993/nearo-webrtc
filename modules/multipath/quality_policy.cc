/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/quality_policy.h"

#include <algorithm>

namespace webrtc {
namespace multipath {
namespace {

// Media budget at which `ChooseQuality` picks the next step up.
constexpr int k1440pMediaBudgetKbps = 12000;
constexpr int k4kMediaBudgetKbps = 25000;
// Share of the usable bandwidth that may go to video; the rest is headroom.
constexpr int kMediaBudgetPercent = 80;

VideoResolution NextHigher(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k1080p:
      return VideoResolution::k1440p;
    case VideoResolution::k1440p:
      return VideoResolution::k4k;
    case VideoResolution::k4k:
      return VideoResolution::k4k;
  }
  return resolution;
}

VideoResolution NextLower(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k1080p:
      return VideoResolution::k1080p;
    case VideoResolution::k1440p:
      return VideoResolution::k1080p;
    case VideoResolution::k4k:
      return VideoResolution::k1440p;
  }
  return resolution;
}

int MediaBudgetKbps(int usable_kbps, int overhead_kbps) {
  return std::max(0, usable_kbps - std::max(0, overhead_kbps)) *
         kMediaBudgetPercent / 100;
}

}  // namespace

QualityTarget ChooseQualityForBandwidth(int usable_bandwidth_kbps,
                                        int overhead_kbps) {
  QualityTarget target;
  target.usable_bandwidth_kbps = std::max(0, usable_bandwidth_kbps);
  const int media_budget =
      MediaBudgetKbps(target.usable_bandwidth_kbps, overhead_kbps);
  if (media_budget >= k4kMediaBudgetKbps) {
    target.resolution = VideoResolution::k4k;
  } else if (media_budget >= k1440pMediaBudgetKbps) {
    target.resolution = VideoResolution::k1440p;
  } else {
    target.resolution = VideoResolution::k1080p;
  }
  target.bitrate_kbps = std::min(media_budget, MaxBitrateKbpsFor(target.resolution));
  return target;
}

QualityTarget ChooseQuality(const std::vector<PathMetrics>& stable_paths,
                            int shared_bottleneck_kbps,
                            int overhead_kbps) {
  int sum_kbps = 0;
  for (const PathMetrics& path : stable_paths) {
    sum_kbps += std::max(0, path.bandwidth_kbps);
  }
  int usable = sum_kbps;
  if (shared_bottleneck_kbps > 0) {
    usable = std::min(usable, shared_bottleneck_kbps);
  }
  return ChooseQualityForBandwidth(usable, overhead_kbps);
}

int MinUsableKbpsFor(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k1080p:
      return 0;
    case VideoResolution::k1440p:
      return k1440pMediaBudgetKbps * 100 / kMediaBudgetPercent;
    case VideoResolution::k4k:
      return k4kMediaBudgetKbps * 100 / kMediaBudgetPercent;
  }
  return 0;
}

int MaxBitrateKbpsFor(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k1080p:
      return 8000;
    case VideoResolution::k1440p:
      return 20000;
    case VideoResolution::k4k:
      return kMax4kPeakBitrateKbps;
  }
  return kMax4kPeakBitrateKbps;
}

int MediaKbpsForTransmittedPeak(int transmitted_peak_kbps,
                                double overhead_ratio) {
  if (transmitted_peak_kbps <= 0) {
    return 0;
  }
  const double ratio = std::max(0.0, overhead_ratio);
  return std::max(1, static_cast<int>(transmitted_peak_kbps / (1.0 + ratio)));
}

int ResolutionWidth(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k1080p:
      return 1920;
    case VideoResolution::k1440p:
      return 2560;
    case VideoResolution::k4k:
      return 3840;
  }
  return 0;
}

int ResolutionHeight(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k1080p:
      return 1080;
    case VideoResolution::k1440p:
      return 1440;
    case VideoResolution::k4k:
      return 2160;
  }
  return 0;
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

QualityController::QualityController(QualityControllerConfig config)
    : config_(config) {
  if (config_.fixed_resolution) {
    resolution_ = *config_.fixed_resolution;
  }
  target_.resolution = resolution_;
}

const QualityTarget& QualityController::Update(int usable_kbps,
                                               int overhead_kbps,
                                               Timestamp now) {
  const int usable = std::max(0, usable_kbps);
  const QualityTarget wanted = ChooseQualityForBandwidth(usable, overhead_kbps);

  if (!config_.fixed_resolution) {
    if (wanted.resolution > resolution_) {
      // Enough for a higher step: wait for it to hold, then go up one step.
      if (higher_since_.IsMinusInfinity()) {
        higher_since_ = now;
      }
      if (now - higher_since_ >= TimeDelta::Millis(config_.up_switch_dwell_ms)) {
        changes_.push_back({now, resolution_, NextHigher(resolution_), usable});
        resolution_ = NextHigher(resolution_);
        // If even the next step is affordable the dwell restarts.
        higher_since_ =
            wanted.resolution > resolution_ ? now : Timestamp::MinusInfinity();
      }
    } else {
      higher_since_ = Timestamp::MinusInfinity();
    }
    const int threshold = MinUsableKbpsFor(resolution_);
    if (threshold > 0 &&
        usable - std::max(0, overhead_kbps) <
            static_cast<int>(threshold * config_.down_switch_margin)) {
      changes_.push_back({now, resolution_, NextLower(resolution_), usable});
      resolution_ = NextLower(resolution_);
      higher_since_ = Timestamp::MinusInfinity();
    }
  }

  target_.resolution = resolution_;
  target_.usable_bandwidth_kbps = usable;
  const int media_budget = MediaBudgetKbps(usable, overhead_kbps);
  target_.bitrate_kbps = std::min(media_budget, MaxBitrateKbpsFor(resolution_));
  bandwidth_limited_ =
      config_.fixed_resolution
          ? false
          : resolution_ < VideoResolution::k4k ||
                target_.bitrate_kbps < MaxBitrateKbpsFor(VideoResolution::k4k);
  return target_;
}

}  // namespace multipath
}  // namespace webrtc
