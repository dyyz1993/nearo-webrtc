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

// Media budget at which `ChooseQuality` picks the next step up. All of
// these are what the step needs at 30 fps, the calibration rate of the
// ladder; at another fps the need scales by `FpsNeedKbps`.
constexpr int k720pMediaBudgetKbps = 3000;
constexpr int k1080pMediaBudgetKbps = 4500;
constexpr int k1440pMediaBudgetKbps = 12000;
constexpr int k4kMediaBudgetKbps = 25000;
// Share of the usable bandwidth that may go to video; the rest is headroom.
constexpr int kMediaBudgetPercent = 80;
// The fps ladder: 30 is the floor of the normal case and 20 the hard floor
// at the very bottom of it. Above 30 the rungs sit 10 apart, below it 5.
constexpr int kBaseFps = 30;
constexpr int kHardFloorFps = 20;
constexpr int kSubFloorStepFps = 5;
constexpr int kSuperFloorStepFps = 10;

int MediaBudgetKbpsFor(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k720p:
      return k720pMediaBudgetKbps;
    case VideoResolution::k1080p:
      return k1080pMediaBudgetKbps;
    case VideoResolution::k1440p:
      return k1440pMediaBudgetKbps;
    case VideoResolution::k4k:
      return k4kMediaBudgetKbps;
  }
  return k720pMediaBudgetKbps;
}

VideoResolution NextHigher(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k720p:
      return VideoResolution::k1080p;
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
    case VideoResolution::k720p:
      return VideoResolution::k720p;
    case VideoResolution::k1080p:
      return VideoResolution::k720p;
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

// The decision for a media budget that has already had the overhead
// subtracted and the 80% media share taken.
QualityTarget ChooseForMediaBudget(int media_budget_kbps, int fps_cap) {
  QualityTarget target;
  if (media_budget_kbps >= k4kMediaBudgetKbps) {
    target.resolution = VideoResolution::k4k;
  } else if (media_budget_kbps >= k1440pMediaBudgetKbps) {
    target.resolution = VideoResolution::k1440p;
  } else if (media_budget_kbps >= k1080pMediaBudgetKbps) {
    target.resolution = VideoResolution::k1080p;
  } else {
    target.resolution = VideoResolution::k720p;
  }
  // Resolution first, then the fps ladder at that resolution: the fps is
  // whatever the same budget sustains there, never above the start fps.
  target.fps =
      ChooseFpsForBudget(media_budget_kbps, target.resolution, fps_cap);
  target.bitrate_kbps =
      std::min(media_budget_kbps, MaxBitrateKbpsFor(target.resolution));
  return target;
}

// Time constant of the input filter the stateful controller applies to the
// media budget samples, in ms.
constexpr double kBudgetFilterTauMs = 200.0;

}  // namespace

int FpsNeedKbps(VideoResolution resolution, int fps) {
  return MediaBudgetKbpsFor(resolution) * std::max(1, fps) / kBaseFps;
}

int NextFpsDown(int fps) {
  if (fps > kBaseFps + kSuperFloorStepFps) {
    // Above the 40 fps rung the ladder steps by 10: 90 -> 80 -> ... -> 50.
    return std::max(kHardFloorFps, (fps - 1) / kSuperFloorStepFps *
                                       kSuperFloorStepFps);
  }
  if (fps > kBaseFps) {
    // 40 -> 30: the last rung above the floor is a full step too.
    return kBaseFps;
  }
  if (fps > kBaseFps - kSubFloorStepFps) {
    return kBaseFps - kSubFloorStepFps;
  }
  return std::max(kHardFloorFps, fps - kSubFloorStepFps);
}

int NextFpsUp(int fps, int fps_cap) {
  int next;
  if (fps < kBaseFps - kSubFloorStepFps) {
    next = kBaseFps - kSubFloorStepFps;
  } else if (fps < kBaseFps) {
    next = kBaseFps;
  } else {
    // Above the floor the mirror of the 10 step down.
    next = (fps / kSuperFloorStepFps + 1) * kSuperFloorStepFps;
  }
  return next > fps_cap ? fps : next;
}

int ChooseFpsForBudget(int media_budget_kbps,
                       VideoResolution resolution,
                       int fps_cap) {
  int fps = std::max(kHardFloorFps, fps_cap);
  while (fps > kHardFloorFps &&
         media_budget_kbps < FpsNeedKbps(resolution, fps)) {
    fps = NextFpsDown(fps);
  }
  return fps;
}

QualityTarget ChooseQualityForBandwidth(int usable_bandwidth_kbps,
                                        int overhead_kbps,
                                        int fps_cap) {
  QualityTarget target =
      ChooseForMediaBudget(MediaBudgetKbps(usable_bandwidth_kbps, overhead_kbps),
                           fps_cap);
  target.usable_bandwidth_kbps = std::max(0, usable_bandwidth_kbps);
  return target;
}

QualityTarget ChooseQuality(const std::vector<PathMetrics>& stable_paths,
                            int shared_bottleneck_kbps,
                            int overhead_kbps,
                            int fps_cap) {
  int sum_kbps = 0;
  for (const PathMetrics& path : stable_paths) {
    sum_kbps += std::max(0, path.bandwidth_kbps);
  }
  int usable = sum_kbps;
  if (shared_bottleneck_kbps > 0) {
    usable = std::min(usable, shared_bottleneck_kbps);
  }
  return ChooseQualityForBandwidth(usable, overhead_kbps, fps_cap);
}

int MinUsableKbpsFor(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k720p:
      return 0;
    case VideoResolution::k1080p:
      return k1080pMediaBudgetKbps * 100 / kMediaBudgetPercent;
    case VideoResolution::k1440p:
      return k1440pMediaBudgetKbps * 100 / kMediaBudgetPercent;
    case VideoResolution::k4k:
      return k4kMediaBudgetKbps * 100 / kMediaBudgetPercent;
  }
  return 0;
}

int MaxBitrateKbpsFor(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k720p:
      return 3500;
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
    case VideoResolution::k720p:
      return 1280;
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
    case VideoResolution::k720p:
      return 720;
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
    case VideoResolution::k720p:
      return "720p";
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
    : config_(config), fps_(std::max(kHardFloorFps, config.start_fps)) {
  if (config_.fixed_resolution) {
    resolution_ = *config_.fixed_resolution;
  }
  target_.resolution = resolution_;
  target_.fps = fps_;
}

const QualityTarget& QualityController::Update(int usable_kbps,
                                               int overhead_kbps,
                                               Timestamp now,
                                               const std::optional<
                                                   ReceiveHealthInput>&
                                                   receive_health) {
  const int usable = std::max(0, usable_kbps);
  const int media_budget = MediaBudgetKbps(usable, overhead_kbps);
  // Filter the per-update budget samples with a ~200 ms exponential
  // average before they reach the ladder: a single probe swing must not
  // throw a switch. The first sample seeds the filter.
  if (last_update_.IsMinusInfinity()) {
    filtered_media_budget_kbps_ = media_budget;
  } else {
    const double elapsed_ms =
        std::clamp(static_cast<double>((now - last_update_).ms()), 0.0, 1000.0);
    const double alpha = 1.0 - std::exp(-elapsed_ms / kBudgetFilterTauMs);
    filtered_media_budget_kbps_ =
        alpha * media_budget + (1.0 - alpha) * filtered_media_budget_kbps_;
  }
  last_update_ = now;
  const int budget = static_cast<int>(filtered_media_budget_kbps_);
  filtered_budget_kbps_ = budget;
  const QualityTarget wanted = ChooseForMediaBudget(budget, config_.start_fps);

  if (!config_.fixed_resolution) {
    // The frame health of the picture the peer actually shows. The budget
    // above only reads capacity: a resolution the loss can no longer show
    // keeps the estimate healthy while the display dies, and only the
    // receiver can say so. Three bars, all measured (see
    // QualityControllerConfig): the share of released frames the decoder
    // rendered - the picture's own verdict -, the gap frames of the
    // window, and the completeness share as the gross-collapse safety
    // net. A sustained failure gives up one rung per dwell, budget or no
    // budget; the hold it sets keeps the ladder from climbing back until
    // the input has proven healthy for the longer recovery dwell. Health
    // only ever steps down and only unblocks the normal ladder on the way
    // back, so the 4K transmitted peak cap and the fps floor rules of the
    // ladder above stay in force either way.
    std::optional<bool> sick;
    std::optional<bool> recovered;
    if (receive_health.has_value() &&
        receive_health->window_frames >= config_.health_min_window_frames) {
      const ReceiveHealthInput& health = *receive_health;
      const bool decode_known = health.decode_ratio >= 0.0;
      // The picture's own verdict leads: a render share under the
      // downgrade bar is sickness whatever the wire says. The gap frames
      // and the completeness share only confirm it - a bandwidth ramp
      // that overruns a shared link drops packets while the display
      // shrugs, and punishing that would brake exactly the probing the
      // ladder needs to climb. Without a render feed the wire evidence
      // stands alone.
      const bool wire_sick =
          health.health_share < config_.health_downgrade_share ||
          health.incomplete_window >= config_.health_max_incomplete_window;
      sick = decode_known
                 ? (health.decode_ratio <
                        config_.health_decode_downgrade_ratio ||
                    (health.decode_ratio < config_.health_gap_confirm_ratio &&
                     wire_sick))
                 : wire_sick;
      recovered =
          (!decode_known ||
           health.decode_ratio >= config_.health_decode_recovery_ratio) &&
          health.incomplete_window <=
              config_.health_recovery_max_incomplete_window &&
          health.health_share >= config_.health_recovery_share;
    }
    if (sick.has_value() && *sick) {
      healthy_since_ = Timestamp::MinusInfinity();
      if (unhealthy_since_.IsMinusInfinity()) {
        unhealthy_since_ = now;
      }
      if (now - unhealthy_since_ >=
          TimeDelta::Millis(config_.health_downgrade_dwell_ms)) {
        if (resolution_ > VideoResolution::k720p) {
          changes_.push_back({now, resolution_, NextLower(resolution_), usable});
          resolution_ = NextLower(resolution_);
        }
        // The dwell restarts at the new rung: a picture that is still
        // dead one rung down gives up the next rung after the same
        // dwell again.
        unhealthy_since_ = now;
        higher_since_ = Timestamp::MinusInfinity();
        health_hold_ = true;
      }
    } else if (recovered.has_value() && *recovered) {
      unhealthy_since_ = Timestamp::MinusInfinity();
      if (health_hold_) {
        if (healthy_since_.IsMinusInfinity()) {
          healthy_since_ = now;
        }
        if (now - healthy_since_ >=
            TimeDelta::Millis(config_.health_recovery_dwell_ms)) {
          health_hold_ = false;
          healthy_since_ = Timestamp::MinusInfinity();
        }
      }
    } else {
      // Unknown evidence (no report, or a window too small to judge), or
      // inside the hysteresis band between the bars: neither timer runs.
      unhealthy_since_ = Timestamp::MinusInfinity();
      healthy_since_ = Timestamp::MinusInfinity();
    }

    if (wanted.resolution > resolution_ && !health_hold_) {
      // A step up has to pay for the framerate the session started at, not
      // the framerate the ladder happens to be at: a resolution the budget
      // can only carry at a lower framerate would take the step and then
      // send the fps ladder down - the capture rate dropping with no
      // bandwidth problem to show for it. The need is priced at
      // `start_fps`, so after a famine has stepped the fps down, a
      // recovered budget still opens the rungs back up. The 4k step also
      // prices the transmitted peak in: the encoder cap of 40 Mbps bounds
      // what the wire sees, so the budget a 4k step may use is what is
      // left of that peak, not what is left of the (possibly far larger)
      // measured bandwidth.
      const VideoResolution next = NextHigher(resolution_);
      const bool pays_at_nominal_fps =
          budget >= FpsNeedKbps(next, config_.start_fps) &&
          (next != VideoResolution::k4k ||
           MediaBudgetKbps(std::min(usable, config_.transmitted_peak_kbps),
                           overhead_kbps) >=
               FpsNeedKbps(next, config_.start_fps));
      if (pays_at_nominal_fps) {
        // Enough for a higher step: wait for it to hold, then go up one
        // step.
        if (higher_since_.IsMinusInfinity()) {
          higher_since_ = now;
        }
        if (now - higher_since_ >=
            TimeDelta::Millis(config_.up_switch_dwell_ms)) {
          changes_.push_back({now, resolution_, NextHigher(resolution_), usable});
          resolution_ = NextHigher(resolution_);
          // If even the next step is affordable the dwell restarts.
          higher_since_ =
              wanted.resolution > resolution_ ? now : Timestamp::MinusInfinity();
        }
      } else {
        higher_since_ = Timestamp::MinusInfinity();
      }
    } else {
      higher_since_ = Timestamp::MinusInfinity();
    }
    const int threshold = MinUsableKbpsFor(resolution_);
    if (threshold > 0 &&
        budget < static_cast<int>(threshold * kMediaBudgetPercent / 100 *
                                  config_.down_switch_margin)) {
      changes_.push_back({now, resolution_, NextLower(resolution_), usable});
      resolution_ = NextLower(resolution_);
      higher_since_ = Timestamp::MinusInfinity();
    }

    // The fps ladder runs at the resolution the controller settled on, so a
    // resolution switch re-prices every rung. Down steps when the filtered
    // budget falls below the same down-switch margin of the current rung's
    // need the resolution steps use - a probe dip must not start an encoder
    // restart; up waits for the full need of the next rung to hold for the
    // same dwell a resolution up-switch does. Pinned by `adapt_fps =
    // false`: the target stays at the start fps.
    const int wanted_fps =
        config_.adapt_fps
            ? ChooseFpsForBudget(budget, resolution_, config_.start_fps)
            : fps_;
    // A famine that reaches the resolution rung's margin is a real
    // collapse, not a probe swing: the framerate sheds immediately (it is
    // the first luxury and sheds wire demand the fastest, which is also
    // what clears the collapse). Only a dip the resolution can still pay
    // for waits out the dwell.
    const int res_threshold = MinUsableKbpsFor(resolution_);
    const bool under_resolution_margin =
        res_threshold > 0 && budget < static_cast<int>(
            res_threshold * kMediaBudgetPercent / 100 *
            config_.down_switch_margin);
    const bool fps_below_margin =
        config_.adapt_fps && fps_ > kHardFloorFps &&
        budget < static_cast<int>(FpsNeedKbps(resolution_, fps_) *
                                  config_.down_switch_margin);
    if (fps_below_margin) {
      if (under_fps_margin_since_.IsMinusInfinity()) {
        under_fps_margin_since_ = now;
      }
      if (under_resolution_margin ||
          now - under_fps_margin_since_ >=
              TimeDelta::Millis(config_.fps_down_dwell_ms)) {
        fps_changes_.push_back({now, fps_, NextFpsDown(fps_), usable, budget});
        fps_ = NextFpsDown(fps_);
        // The dwell restarts at the new rung: a budget that keeps falling
        // gives up the next rung after the same dwell again.
        under_fps_margin_since_ = now;
        higher_fps_since_ = Timestamp::MinusInfinity();
      }
    } else {
      under_fps_margin_since_ = Timestamp::MinusInfinity();
    }
    if (!fps_below_margin && wanted_fps > fps_) {
      if (higher_fps_since_.IsMinusInfinity()) {
        higher_fps_since_ = now;
      }
      if (now - higher_fps_since_ >=
          TimeDelta::Millis(config_.up_switch_dwell_ms)) {
        fps_changes_.push_back(
            {now, fps_, NextFpsUp(fps_, config_.start_fps), usable, budget});
        fps_ = NextFpsUp(fps_, config_.start_fps);
        higher_fps_since_ =
            wanted_fps > fps_ ? now : Timestamp::MinusInfinity();
      }
    } else {
      higher_fps_since_ = Timestamp::MinusInfinity();
    }
  }

  target_.resolution = resolution_;
  target_.fps = fps_;
  target_.usable_bandwidth_kbps = usable;
  // The bitrate tracks the raw budget - it is the continuous knob and has
  // to answer a collapse immediately; only the switch decisions above read
  // the filtered budget.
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
