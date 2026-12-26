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

const char* FpsChangeReasonName(FpsChangeReason reason) {
  switch (reason) {
    case FpsChangeReason::kFamine:
      return "famine";
    case FpsChangeReason::kCollapse:
      return "collapse";
    case FpsChangeReason::kSurplus:
      return "surplus";
    case FpsChangeReason::kFpsProtection:
      return "fps-protection";
    case FpsChangeReason::kFpsTrade:
      return "fps-trade";
    case FpsChangeReason::kCarried:
      return "carried";
  }
  return "unknown";
}

const char* QualityChangeReasonName(QualityChangeReason reason) {
  switch (reason) {
    case QualityChangeReason::kBudgetUp:
      return "budget-up";
    case QualityChangeReason::kBudgetDown:
      return "budget-down";
    case QualityChangeReason::kHealth:
      return "health";
    case QualityChangeReason::kFpsProtection:
      return "fps-protection";
    case QualityChangeReason::kFpsTrade:
      return "fps-trade";
    case QualityChangeReason::kCarried:
      return "carried";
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
                                                   receive_health,
                                               bool fps_ladder_ready,
                                               int delivered_fps,
                                               bool budget_known) {
  const int usable = std::max(0, usable_kbps);
  const int media_budget = MediaBudgetKbps(usable, overhead_kbps);
  const QualityTarget entry = target_;

  if (!budget_known) {
    // A momentary blackout of the path set: there is no budget evidence
    // at all. The ladders and every timer of theirs hold and reset - a
    // zero estimate would otherwise be read as a famine, walk both
    // ladders down and cost seconds of climbing to undo. The filter
    // keeps the budget it had, so the rung decisions resume where they
    // were; the bitrate still follows the raw (zero) budget, which is
    // what takes the wire quiet. When the paths come back the famine
    // timers start from zero.
    blackout_hold_ = true;
    higher_since_ = Timestamp::MinusInfinity();
    under_fps_margin_since_ = Timestamp::MinusInfinity();
    famine_confirmed_ = false;
    famine_over_since_ = Timestamp::MinusInfinity();
    fps_up_window_start_ = Timestamp::MinusInfinity();
    fps_up_windows_ = 0;
    fps_protection_since_ = Timestamp::MinusInfinity();
    unhealthy_since_ = Timestamp::MinusInfinity();
    healthy_since_ = Timestamp::MinusInfinity();
    hold_release_since_ = Timestamp::MinusInfinity();
    realized_low_since_ = Timestamp::MinusInfinity();
    target_.usable_bandwidth_kbps = usable;
    target_.bitrate_kbps =
        std::min(media_budget, MaxBitrateKbpsFor(resolution_));
    bandwidth_limited_ =
        !config_.fixed_resolution &&
        (resolution_ < VideoResolution::k4k ||
         target_.bitrate_kbps < MaxBitrateKbpsFor(VideoResolution::k4k));
    return target_;
  }
  blackout_hold_ = false;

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
    // The floor the fps protection keeps, lifted here so both the fps
    // ladder below and the carried frame rate bar read the same number.
    const int protected_fps_floor =
        config_.fps_hold_floor > 0
            ? std::min(config_.start_fps, config_.fps_hold_floor)
            : config_.start_fps;
    const bool display_first =
        config_.fps_hold_floor > 0 &&
        config_.start_fps > config_.fps_hold_floor;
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
      hold_release_since_ = Timestamp::MinusInfinity();
      if (unhealthy_since_.IsMinusInfinity()) {
        unhealthy_since_ = now;
      }
      if (now - unhealthy_since_ >=
          TimeDelta::Millis(config_.health_downgrade_dwell_ms)) {
        // The rung the evidence gave up: the highest of the episode, taken
        // before the step down - the release condition below prices the
        // budget against the rung that died, not the one it landed on.
        const VideoResolution rung = resolution_;
        if (rung > VideoResolution::k720p) {
          changes_.push_back({now, rung, NextLower(rung), usable, budget,
                              QualityChangeReason::kHealth});
          // The rung the evidence gave up stays unclimbed (see
          // `rung_backoff_ms`): the swing that follows a dead phase would
          // otherwise price it straight back into the next one.
          BanRung(rung, now);
          resolution_ = NextLower(rung);
        }
        // The dwell restarts at the new rung: a picture that is still
        // dead one rung down gives up the next rung after the same
        // dwell again.
        unhealthy_since_ = now;
        higher_since_ = Timestamp::MinusInfinity();
        health_hold_ = true;
        hold_rung_ = std::max(hold_rung_.value_or(rung), rung);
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
          hold_rung_.reset();
        } else if (hold_rung_.has_value() &&
                   config_.health_hold_release_ms > 0 &&
                   budget < FpsNeedKbps(*hold_rung_, config_.start_fps)) {
          // Early release: the recovery bars hold and the budget no longer
          // pays for the rung the episode lost, so the bandwidth ladder is
          // its own gate - it cannot climb until the budget recovers past
          // the need, which is exactly the protection the hold was bought
          // for. Without it a startup collapse pins the ladder for the
          // full dwell (measured: 13.2 s on the sweep) even though every
          // later climb is priced by a budget that no longer includes the
          // wire that died. Any tick where the budget pays for the lost
          // rung again restarts the count: that is the case the hold
          // exists for.
          if (hold_release_since_.IsMinusInfinity()) {
            hold_release_since_ = now;
          }
          if (now - hold_release_since_ >=
              TimeDelta::Millis(config_.health_hold_release_ms)) {
            health_hold_ = false;
            healthy_since_ = Timestamp::MinusInfinity();
            hold_release_since_ = Timestamp::MinusInfinity();
            hold_rung_.reset();
          }
        } else {
          hold_release_since_ = Timestamp::MinusInfinity();
        }
      }
    } else {
      // Unknown evidence (no report, or a window too small to judge), or
      // inside the hysteresis band between the bars: neither timer runs.
      unhealthy_since_ = Timestamp::MinusInfinity();
      healthy_since_ = Timestamp::MinusInfinity();
      hold_release_since_ = Timestamp::MinusInfinity();
    }

    if (wanted.resolution > resolution_ && !health_hold_ &&
        now >= fps_protection_hold_until_ && now >= realized_reclaim_until_ &&
        !RungBanned(NextHigher(resolution_), now)) {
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
      // measured bandwidth. The fps protection's hold keeps the rung it
      // gave up unclimbed for the reclaim time - the swing that follows a
      // famine would otherwise price it straight back into the next one.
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
          changes_.push_back({now, resolution_, NextHigher(resolution_), usable,
                              budget, QualityChangeReason::kBudgetUp});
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
      changes_.push_back({now, resolution_, NextLower(resolution_), usable,
                          budget, QualityChangeReason::kBudgetDown});
      resolution_ = NextLower(resolution_);
      higher_since_ = Timestamp::MinusInfinity();
    }

    // The carried frame rate bar: what the wire delivered to the
    // receiver's decoder against what the current rung claims. The budget
    // reads capacity, which a loss pattern can leave healthy while the
    // picture dies - and a cap that was written too low leaves the
    // estimate honest while the encoder is starved below the rung. Either
    // way the display rate is the product's verdict. Delivered evidence
    // only ever steps down, never up, and never into the budget or the
    // EMA: a rung held under `realized_fps_ratio` of its claim for
    // `realized_down_dwell_ms` is given up - resolution first while there
    // is resolution above 720p to give (the display rate is the goal, an
    // fps step costs every frame after it), the fps rung otherwise. The
    // hold after the step keeps the ladder from pricing the rung straight
    // back during the swing that follows.
    if (display_first && config_.realized_fps_ratio > 0 && delivered_fps >= 0 &&
        fps_ladder_ready && now >= realized_settle_until_) {
      const bool realized =
          delivered_fps >= config_.realized_fps_ratio * fps_;
      if (!realized) {
        if (realized_low_since_.IsMinusInfinity()) {
          realized_low_since_ = now;
        } else if (now - realized_low_since_ >=
                   TimeDelta::Millis(config_.realized_down_dwell_ms)) {
          if (resolution_ > VideoResolution::k720p &&
              (display_first || fps_ > protected_fps_floor)) {
            changes_.push_back({now, resolution_, NextLower(resolution_),
                                usable, budget, QualityChangeReason::kCarried,
                                delivered_fps});
            BanRung(resolution_, now);
            resolution_ = NextLower(resolution_);
            higher_since_ = Timestamp::MinusInfinity();
          } else if (fps_ > kHardFloorFps) {
            fps_changes_.push_back(
                {now, fps_, NextFpsDown(fps_), usable, budget,
                 FpsNeedKbps(resolution_, fps_), overhead_kbps,
                 FpsChangeReason::kCarried, delivered_fps});
            fps_ = NextFpsDown(fps_);
          }
          // The rung(s) this step gave up stay unclimbed for the reclaim
          // time, the same hold the fps protection sets.
          const Timestamp reclaim =
              now + TimeDelta::Millis(config_.realized_reclaim_ms);
          fps_protection_hold_until_ =
              std::max(fps_protection_hold_until_, reclaim);
          realized_reclaim_until_ =
              std::max(realized_reclaim_until_, reclaim);
        }
      } else {
        realized_low_since_ = Timestamp::MinusInfinity();
      }
    }

    const int res_threshold = MinUsableKbpsFor(resolution_);
    const bool under_resolution_margin =
        res_threshold > 0 && budget < static_cast<int>(
            res_threshold * kMediaBudgetPercent / 100 *
            config_.down_switch_margin);

    // The fps ladder runs at the resolution the controller settled on, so
    // a resolution switch re-prices every rung. It reads two things: how
    // long the famine below the rung's margin has held, and whether the
    // surplus above the next rung's need has held window after window.
    //
    // Before the media flows there is no estimate worth reading - the
    // startup famine it would read would walk the whole ladder down and
    // then have to climb back rung by rung, so the ladder holds and its
    // timers reset; the resolution ladder above still runs.
    if (!fps_ladder_ready || !config_.adapt_fps) {
      under_fps_margin_since_ = Timestamp::MinusInfinity();
      famine_confirmed_ = false;
      famine_over_since_ = Timestamp::MinusInfinity();
      fps_up_window_start_ = Timestamp::MinusInfinity();
      fps_up_windows_ = 0;
      fps_protection_since_ = Timestamp::MinusInfinity();
    } else {
      const bool fps_below_margin =
          fps_ > kHardFloorFps &&
          budget < static_cast<int>(FpsNeedKbps(resolution_, fps_) *
                                    config_.down_switch_margin);
      if (fps_below_margin) {
        // A famine: the budget stopped paying for the current rung (its
        // need times the down margin). The dwell says it is not a probe
        // swing; what happens after it is the fps protection's choice -
        // above the floor, the framerate keeps and a resolution rung
        // goes (over its own, longer confirm: it restarts the encoder).
        if (under_fps_margin_since_.IsMinusInfinity()) {
          under_fps_margin_since_ = now;
          fps_protection_since_ = Timestamp::MinusInfinity();
        }
        const bool dwell_held =
            now - under_fps_margin_since_ >=
            TimeDelta::Millis(config_.fps_down_dwell_ms);
        if (dwell_held && (display_first || fps_ > protected_fps_floor) &&
            resolution_ > VideoResolution::k720p) {
          if (fps_protection_since_.IsMinusInfinity()) {
            fps_protection_since_ = now;
          }
          if (now - fps_protection_since_ >=
              TimeDelta::Millis(config_.fps_protected_resolution_confirm_ms)) {
            changes_.push_back({now, resolution_, NextLower(resolution_),
                                usable, budget,
                                QualityChangeReason::kFpsProtection});
            resolution_ = NextLower(resolution_);
            higher_since_ = Timestamp::MinusInfinity();
            // The rung stays unclimbed until the reclaim hold is over,
            // and the famine counts as confirmed from here on.
            fps_protection_hold_until_ =
                now + TimeDelta::Millis(config_.fps_protection_reclaim_ms);
            fps_protection_since_ = Timestamp::MinusInfinity();
            famine_confirmed_ = true;
          }
        } else if (dwell_held &&
                   (famine_confirmed_ ||
                    now - under_fps_margin_since_ >=
                        TimeDelta::Millis(config_.fps_down_dwell_ms +
                                          config_.fps_down_confirm_ms))) {
          // Either the famine is already confirmed (the next rungs shed
          // one dwell apart) or the first one has held dwell + confirm:
          // give up a rung. Under the resolution's own margin it is a
          // collapse - the evidence says the resolution itself is the
          // problem, so no more confirmation than the dwell.
          fps_changes_.push_back(
              {now, fps_, NextFpsDown(fps_), usable, budget,
               FpsNeedKbps(resolution_, fps_), overhead_kbps,
               under_resolution_margin ? FpsChangeReason::kCollapse
                                       : FpsChangeReason::kFamine});
          fps_ = NextFpsDown(fps_);
          // The dwell restarts at the new rung: a budget that keeps
          // falling sheds the next rung one dwell later.
          under_fps_margin_since_ = now;
          fps_protection_since_ = Timestamp::MinusInfinity();
          famine_confirmed_ = true;
        }
        famine_over_since_ = Timestamp::MinusInfinity();
      } else {
        // Above the margin: the protection ask lapses, and a famine
        // latch that has stayed out of the margin this long clears.
        under_fps_margin_since_ = Timestamp::MinusInfinity();
        fps_protection_since_ = Timestamp::MinusInfinity();
        if (famine_confirmed_) {
          if (famine_over_since_.IsMinusInfinity()) {
            famine_over_since_ = now;
          }
          if (now - famine_over_since_ >=
              TimeDelta::Millis(config_.fps_famine_over_ms)) {
            famine_confirmed_ = false;
          }
        } else {
          famine_over_since_ = Timestamp::MinusInfinity();
        }
        // The climb: every update of `fps_up_confirm_windows` consecutive
        // windows has to see the budget pay the margin over the next
        // rung's full need. One shortfall update restarts the count -
        // that is the whole point, the old single dwell could be passed
        // by an estimate swing and then paid for on the way back down.
        const int next_fps = NextFpsUp(fps_, config_.start_fps);
        const bool surplus =
            next_fps > fps_ &&
            budget >= static_cast<int>(FpsNeedKbps(resolution_, next_fps) *
                                       config_.fps_up_margin) &&
            // A carried step just shed this rung because the wire could
            // not show it; the surplus windows must not price it straight
            // back while the reclaim hold is on - the same reason the
            // resolution climb above holds.
            now >= realized_reclaim_until_;
        if (surplus) {
          if (fps_up_window_start_.IsMinusInfinity()) {
            fps_up_window_start_ = now;
            fps_up_windows_ = 0;
          }
          if (now - fps_up_window_start_ >=
              TimeDelta::Millis(config_.fps_up_window_ms)) {
            ++fps_up_windows_;
            fps_up_window_start_ = now;
          }
          if (fps_up_windows_ >= config_.fps_up_confirm_windows) {
            fps_changes_.push_back(
                {now, fps_, next_fps, usable, budget,
                 FpsNeedKbps(resolution_, next_fps), overhead_kbps,
                 FpsChangeReason::kSurplus});
            fps_ = next_fps;
            // Climb one rung per confirmation, however much surplus is
            // left; the next window set starts now.
            fps_up_window_start_ = now;
            fps_up_windows_ = 0;
          }
        } else {
          fps_up_window_start_ = Timestamp::MinusInfinity();
          fps_up_windows_ = 0;
        }
        // The trade: a display-first session was asked for a framerate
        // this resolution stops short of, and the resolution one rung
        // down pays for the full ask with margin to spare. The framerate
        // is the product here - the user's rule is that dropping is a
        // means, not an end, and that a session asked for 60 must get 60
        // whenever something on the ladder can pay for it. The trade is
        // one encoder restart doing both halves: resolution down one
        // rung, fps up to the next rung. Priced wider than the climb
        // (`fps_trade_margin` over `fps_up_margin`) so it never sits at
        // the budget's edge, and held off while any of the reclaim
        // holds, the protection hold, or the receive health hold is on -
        // the same guards the climb answers to.
        const bool trade_wanted =
            display_first && resolution_ > VideoResolution::k720p &&
            next_fps > fps_ &&
            budget < static_cast<int>(FpsNeedKbps(resolution_, next_fps) *
                                      config_.fps_up_margin) &&
            budget >= static_cast<int>(
                FpsNeedKbps(NextLower(resolution_), next_fps) *
                config_.fps_trade_margin) &&
            now >= realized_reclaim_until_ &&
            now >= fps_protection_hold_until_ && !health_hold_;
        if (trade_wanted) {
          if (fps_trade_window_start_.IsMinusInfinity()) {
            fps_trade_window_start_ = now;
            fps_trade_windows_ = 0;
          }
          if (now - fps_trade_window_start_ >=
              TimeDelta::Millis(config_.fps_up_window_ms)) {
            ++fps_trade_windows_;
            fps_trade_window_start_ = now;
          }
          if (fps_trade_windows_ >= config_.fps_trade_confirm_windows) {
            fps_changes_.push_back(
                {now, fps_, next_fps, usable, budget,
                 FpsNeedKbps(NextLower(resolution_), next_fps), overhead_kbps,
                 FpsChangeReason::kFpsTrade});
            changes_.push_back({now, resolution_, NextLower(resolution_),
                                usable, budget,
                                QualityChangeReason::kFpsTrade});
            resolution_ = NextLower(resolution_);
            fps_ = next_fps;
            fps_trade_window_start_ = Timestamp::MinusInfinity();
            fps_trade_windows_ = 0;
            // The rung(s) this move left behind stay unclimbed for the
            // reclaim time - the swing that follows a restart must not
            // price them straight back - and the carried bar holds off
            // for the settle time.
            const Timestamp reclaim =
                now + TimeDelta::Millis(config_.fps_protection_reclaim_ms);
            fps_protection_hold_until_ =
                std::max(fps_protection_hold_until_, reclaim);
            realized_reclaim_until_ =
                std::max(realized_reclaim_until_, reclaim);
            higher_since_ = Timestamp::MinusInfinity();
            fps_protection_since_ = Timestamp::MinusInfinity();
            famine_confirmed_ = false;
          }
        } else {
          fps_trade_window_start_ = Timestamp::MinusInfinity();
          fps_trade_windows_ = 0;
        }
      }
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
  // A rung moved this tick: the encoder restarts on the next frame and its
  // keyframe burst reads as a low delivered rate. The carried frame rate
  // bar holds off for the settle time so the restart cannot feed itself a
  // second step.
  if (entry.resolution != resolution_ || entry.fps != fps_) {
    realized_settle_until_ = now + TimeDelta::Millis(config_.realized_settle_ms);
  }
  return target_;
}

void QualityController::BanRung(VideoResolution rung, Timestamp now) {
  if (config_.rung_backoff_ms <= 0 || config_.fps_hold_floor <= 0 ||
      config_.start_fps <= config_.fps_hold_floor) {
    return;
  }
  const auto last = rung_last_strike_at_.find(rung);
  if (last != rung_last_strike_at_.end() &&
      now - last->second > TimeDelta::Millis(120000)) {
    rung_strikes_[rung] = 0;
  }
  const int strikes = ++rung_strikes_[rung];
  const int64_t ms = std::min<int64_t>(
      int64_t{config_.rung_backoff_ms} << std::min(strikes - 1, 7), 120000);
  rung_backoff_until_.insert_or_assign(rung, now + TimeDelta::Millis(ms));
  rung_last_strike_at_.insert_or_assign(rung, now);
}

bool QualityController::RungBanned(VideoResolution rung, Timestamp now) const {
  const auto it = rung_backoff_until_.find(rung);
  return it != rung_backoff_until_.end() && now < it->second;
}

int64_t QualityController::rung_backoff_remaining_ms(VideoResolution resolution,
                                                     Timestamp now) const {
  const auto it = rung_backoff_until_.find(resolution);
  if (it == rung_backoff_until_.end() || now >= it->second) {
    return 0;
  }
  return (it->second - now).ms();
}

}  // namespace multipath
}  // namespace webrtc
