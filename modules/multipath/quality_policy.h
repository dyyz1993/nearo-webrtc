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

#include <map>
#include <optional>
#include <vector>

#include "api/units/timestamp.h"
#include "modules/multipath/path_types.h"

namespace webrtc {
namespace multipath {

enum class VideoResolution {
  k720p,
  k1080p,
  k1440p,
  k4k,
};

// Frame level receive health as the receiving endpoint reported it (see
// ReceiveHealthStats for how the receiver derives it). A missing report -
// nothing received yet, or the last one stale - is carried as nullopt by
// the callers and reads as neither health nor sickness.
struct ReceiveHealthInput {
  // Share of the receiver window's frames that were released complete
  // (parity repair included).
  double health_share = 1.0;
  // Frames the share was computed over, and how many of them were
  // released with a gap.
  uint32_t window_frames = 0;
  uint32_t incomplete_window = 0;
  // Trailing run of frames released with a gap.
  uint32_t incomplete_run = 0;
  // How far the slowest frame of the window fell behind the fastest one,
  // in ms (release time minus wire RTP timestamp, differences only: the
  // stamp base is unknown). A stream where every frame is equally late is
  // just a delayed stream; a stream whose tail falls behind its floor is
  // queueing up, and the receiver drops the frames that queue past their
  // display deadline before it ever decodes them.
  int64_t delay_spread_ms = 0;
  // Picture loss requests (RTCP PLI/FIR) the receiver's decoder made
  // inside the window. This is the frame health of the picture itself,
  // past the wire: a stream the decoder cannot keep whole asks for key
  // frames over and over, while its frames arrive complete on the wire.
  uint32_t pli_window = 0;
  // Share of the window's released frames the receiver's decoder rendered,
  // in [0, 1]. The frame health of the picture: a stream can release every
  // frame complete and on time and still show none of them, when the
  // frame buffer drops them past their display deadline. -1 when the
  // receiver has no render feed or the window is too quiet to judge.
  double decode_ratio = -1.0;
};

struct QualityTarget {
  VideoResolution resolution = VideoResolution::k1080p;
  int bitrate_kbps = 0;
  int usable_bandwidth_kbps = 0;
  // Capture and encode frame rate the policy settled on. 30 is the floor of
  // the normal case; the fps ladder below explains when it moves.
  int fps = 30;
};

// The policy, in the order the product gives way:
//
// 1. Fill the measured bandwidth with the highest resolution that fits, up
//    to 4K. A step is affordable when the media budget - 80% of what is
//    left of the usable bandwidth after the overhead (parity,
//    retransmissions, control) is subtracted - reaches its threshold:
//    25 Mbps for 4K, 12 Mbps for 1440p, 4.5 Mbps for 1080p. Below that the
//    step is 720p, whose budget never starves the stream entirely: its
//    bitrate follows the budget down to the floor.
// 2. Framerate, with the fps protection: a session whose capture rate
//    started above `fps_hold_floor` (50) sheds resolution first. The
//    display rate is the product goal; an fps step only re-rates the
//    capture while a resolution step restarts the encoder - so while the
//    framerate is above its floor and there is resolution left to give
//    (above 720p), a famine gives up a resolution rung and keeps the
//    framerate. Below the floor, or at 720p, the framerate gives way:
//    30 fps is what every threshold above is calibrated for, and a
//    stream running faster needs its budget scaled linearly
//    (`FpsNeedKbps`). The rungs step 60 -> 50 -> 40 -> 30 above the
//    floor (a `--fps` start above 60 walks the same rungs:
//    90 -> 80 -> ...), and the policy never raises the fps above the
//    start value. A resolution step up is only taken when the budget
//    pays for the step at the framerate the session started at - a step
//    the budget can only carry at a reduced framerate would walk the
//    fps down without a bandwidth problem, so it waits. Every rung the
//    ladder gives up or climbs is recorded with the budget, the need
//    and the overhead that decided it.
// 3. At 30 fps the resolution gives way first: 1440p -> 1080p -> 720p, per
//    the thresholds above. 720p at 30 fps needs 3000 kbps of media budget -
//    with the parity overhead already priced in, because the budget is
//    taken after it. That is 3750 kbps of usable bandwidth before
//    overhead at the 80% share.
// 4. Only when the stream is at 720p/30 fps and the budget still cannot
//    sustain it does the framerate drop below the floor, in steps of 5:
//    30 -> 25 (budget under 3000 kbps, i.e. the 720p@30 need) -> 20
//    (under 2500 kbps, the linear need at 25). 20 fps is the hard floor;
//    below it the bitrate alone follows the budget.
//
// The rungs above are the policy (`ChooseQualityForBandwidth`). The stateful
// `QualityController` filters measurement noise around them: the media
// budget it decides on is a ~200 ms exponential average of the per-update
// samples, so a single probe swing - a path re-probing after a bottleneck
// change, a burst of parity scheduled against a collapsed media rate - does
// not throw a switch. A budget change that holds decays through the filter
// in a few hundred milliseconds and moves the ladder. Around the rungs the
// resolution hysteresis applies as before: a step is given up when the
// filtered budget falls below `down_switch_margin` (0.80) of its need -
// 2400 kbps for the 720p@30 rung - and taken up only after the next rung's
// full need held for `up_switch_dwell_ms`.
//
// The fps rungs get the stronger of the two hystereses, because the
// estimate does not dip - it swings. A famine below the current rung's
// margin has to hold for `fps_down_dwell_ms` + `fps_down_confirm_ms`
// (250 + 500 ms) before the first rung of that famine goes; the famine is
// then latched, and the next rungs wait only the dwell, so a real
// collapse still sheds a rung every 250 ms until the budget holds back
// above the margin for `fps_famine_over_ms`. The climb is stricter than
// the descent: `fps_up_confirm_windows` (3) consecutive windows of
// `fps_up_window_ms` (500 ms) - 1.5 s, about two group probe periods on a
// 300 ms RTT wire and ~2x the longest "affordable" phase a swinging
// estimate produces - each of them without a single update under
// `fps_up_margin` (1.10) times the next rung's full need. The asymmetry
// is deliberate: descent is safety, climb is a bet.
//
// While the media is not flowing yet (no path is up), the fps ladder
// holds entirely: the startup would otherwise read a famine out of a
// zero estimate, walk to the bottom and spend seconds climbing back.
//
// The bandwidth ladder has one blind spot: it only reads capacity. A
// resolution the loss can no longer show keeps the bandwidth estimate
// perfectly healthy while the picture dies - frames can arrive complete
// and on time and still not be shown, because the receiver drops them past
// their display deadline and loses the dependency structure, and nothing
// in the budget says so. The controller therefore also reads the frame
// level receive health the receiving endpoint reports over the wire (the
// kHealth message): the share of its window's released frames that the
// decoder rendered, the gap frames of the window, and the completeness
// share as the gross-collapse safety net. Any bar that stays crossed for
// `health_downgrade_dwell_ms` forces the resolution down one rung whatever
// the budget says, one dwell per rung; while the hold is on, the bandwidth
// ladder may not climb. Going back up needs all of the healthy bars held
// for the longer `health_recovery_dwell_ms`, so the policy settles instead
// of oscillating between the rung the loss kills and the rung it can
// carry. Health only ever pushes down and only unblocks the normal ladder
// on the way back, so it cannot override the 4K transmitted-peak cap or
// the fps floor rules: a step is given up first, the framerate follows the
// budget at the resolution that is left.
//
// The 4K step's peak is capped at 40 Mbps, and that cap is a transmitted
// one: media, parity and retransmissions together, over any send window,
// keyframe included.
QualityTarget ChooseQuality(const std::vector<PathMetrics>& stable_paths,
                            int shared_bottleneck_kbps = 0,
                            int overhead_kbps = 0,
                            int fps_cap = 30);

// Same decision for a bundle whose usable bandwidth is already known.
// `fps_cap` is the framerate the session starts with (`--fps`); the policy
// picks the highest ladder rung at or under it that the budget sustains.
QualityTarget ChooseQualityForBandwidth(int usable_bandwidth_kbps,
                                        int overhead_kbps = 0,
                                        int fps_cap = 30);

// Bandwidth a resolution step needs in automatic mode, and the bitrate
// ceiling of each step. A step needs the media budget (80% of what is left
// after overhead) to reach the thresholds of `ChooseQuality`: 4.5 Mbps for
// 1080p, 12 Mbps for 1440p and 25 Mbps for 4K. 720p is the floor step and
// needs no minimum.
int MinUsableKbpsFor(VideoResolution resolution);
// The bitrate ceiling of each step. 720p, 1080p and 1440p are encoder caps.
// The 4k value is the transmitted peak (`kMax4kPeakBitrateKbps`): an encoder
// that runs at it would transmit well past it once parity and
// retransmissions are added, so a 4k sender prices its overhead into the cap
// with `MediaKbpsForTransmittedPeak` before encoding.
int MaxBitrateKbpsFor(VideoResolution resolution);

// Media budget a resolution step needs at `fps` (the step thresholds are
// the same number at 30 fps, the calibration rate). Linear in fps.
int FpsNeedKbps(VideoResolution resolution, int fps);

// The fps ladder: the highest rung at or under `fps_cap` whose need
// (`FpsNeedKbps`) fits `media_budget_kbps`. Steps down towards 30 while the
// budget cannot pay for the rung, and below 30 (only ever at 720p) down to
// the 20 fps hard floor.
int ChooseFpsForBudget(int media_budget_kbps,
                       VideoResolution resolution,
                       int fps_cap);
// One rung down and up the fps ladder. 20 fps is the floor; above 30 the
// rungs are 10 apart (60 -> 50 -> 40 -> 30), below it 5 apart
// (30 -> 25 -> 20). `NextFpsUp` never goes past `fps_cap`.
int NextFpsDown(int fps);
int NextFpsUp(int fps, int fps_cap);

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
  // How long a rung's budget has to stay under the down margin before the
  // rung is given up. The bitrate answers a collapse immediately; the rung
  // switch is an encoder restart - a keyframe burst onto the very paths
  // whose estimate is dipping - so a rung is not given up until the famine
  // has outlasted the probe swings a high loss, high RTT path set rides
  // on. Without it a session at 20% loss on a 250 ms RTT wire gave up the
  // whole fps ladder (60 to 20) and climbed back, over and over: 113 rung
  // changes in one 45 s real link run, each descent costing keyframes.
  // 250 ms keeps that cascade from completing while a real collapse still
  // sheds demand within a couple of control passes.
  int fps_down_dwell_ms = 250;
  // The confirm on top of the dwell: the first fps rung of a famine goes
  // only after the budget has held under the margin for dwell + confirm
  // (250 + 500 ms here - the "affordable" phases a swinging estimate
  // produces last 0.2-0.8 s, so 250 ms alone cannot tell a famine from
  // one of them). The famine then counts as confirmed: the next rungs
  // wait only the dwell, so a true collapse still sheds a rung per
  // 250 ms, and the latch clears once the budget has held back above the
  // margin for `fps_famine_over_ms`.
  int fps_down_confirm_ms = 500;
  int fps_famine_over_ms = 250;
  // Climbing the fps ladder takes `fps_up_confirm_windows` consecutive
  // windows of `fps_up_window_ms`, every update of every window seeing
  // the budget pay `fps_up_margin` times the next rung's full need. One
  // shortfall tick restarts the count from zero: the estimate swings
  // across a rung's need for fractions of a second on a regular basis,
  // and every climb it buys is paid back by the next dip - the rung
  // round trips the old 200 ms dwell produced are what this replaces.
  double fps_up_margin = 1.10;
  int fps_up_window_ms = 500;
  int fps_up_confirm_windows = 3;
  // While the framerate is above this floor, a famine gives up a
  // resolution rung first and keeps the framerate: the display rate is
  // the product goal, an fps step sheds demand by re-rating the capture
  // alone, and a resolution step costs an encoder restart - so it is
  // asked for over a longer confirm (`fps_down_dwell_ms` +
  // `fps_protected_resolution_confirm_ms`), not on the dwell alone. 0
  // turns the protection off. A session starting at or below the floor
  // has its effective floor at the start fps, which leaves the 30 fps
  // scenarios on the old order.
  int fps_hold_floor = 50;
  // The confirm of the protection step above.
  int fps_protected_resolution_confirm_ms = 1750;
  // After a protection step, the rung it gave up stays unclimbed this
  // long: a famine that priced the ladder down is followed by a swing
  // that would climb it straight back into the next famine.
  int fps_protection_reclaim_ms = 10000;
  // The trade, for a display-first session (start fps above the hold
  // floor): this resolution cannot pay the next fps rung at the climb
  // margin, but the resolution one rung down pays for it at
  // `fps_trade_margin` - a wider margin than the climb's, the trade
  // restarts the encoder and must not sit at the budget's edge. Confirmed
  // over `fps_trade_confirm_windows` windows of `fps_up_window_ms`, the
  // same restart-the-count-on-a-shortfall rule as the climb. One move,
  // one encoder restart: resolution down one rung, fps up to the rung the
  // session asked for.
  double fps_trade_margin = 1.25;
  int fps_trade_confirm_windows = 3;
  // Receive health, as reported by the receiving endpoint over its sliding
  // window (kReceiveHealthWindowMs). The bars were set from the harness
  // measurements this feedback path was built from; see the header comment
  // of `Update` for the reasoning.
  //
  // Decode side: the share of the window's released frames the receiver's
  // decoder rendered. This is the picture's own verdict. Measured at 40%
  // uniform loss with the display dead, it sits under 0.45 for seconds at
  // a time on every seed; the worst healthy case measured (20% loss,
  // degraded-but-alive at 1440p) holds 0.87, and a stream that loses the
  // picture for a switch gap reads unknown because the sender stopped
  // releasing. The bar between those is 0.5.
  double health_decode_downgrade_ratio = 0.50;
  // Wire side: frames released with a gap inside the window. One such
  // frame costs the display its dependents until RTX fills the hole
  // (measured: ~13 display frames per gap frame at 40% loss). Healthy runs
  // at 0-30% loss never held 4 in the window (0 sustained samples across
  // the calibration matrix); dead runs at 40% held it for 1.7-2.4 s. Gaps
  // on their own are not sickness though: a bandwidth ramp that briefly
  // overruns a shared uplink drops packets too, and the picture survives
  // it - so the bar only counts when the render share confirms the damage
  // (below `health_gap_confirm_ratio`), or when there is no render feed at
  // all to confirm with.
  uint32_t health_max_incomplete_window = 4;
  // Render share under which gap frames count as damage rather than as a
  // retransmission chore. The 0.9 healthy band sits above it; a stream at
  // 0.9+ with gap frames is repairing in the background, which the 0-30%
  // calibration runs show it does without losing the picture.
  double health_gap_confirm_ratio = 0.80;
  // Gross collapse of the completeness share - the erasure design giving
  // up on half the frames. A safety net for loss patterns the calibration
  // matrix did not contain; it never fired in it.
  double health_downgrade_share = 0.50;
  // How long any of the bars above has to hold before one rung is given
  // up. The receiver window is 2 s, so a picture that dies is already
  // ~2 s old when the evidence arrives; the dwell adds a small margin
  // against a single unlucky window.
  int health_downgrade_dwell_ms = 500;
  // Healthy again: the decode ratio holds at or above this, the window
  // holds at most this many gap frames and the share at or above
  // `health_recovery_share`. Measured at 720p/40% loss (the rung the
  // ladder can settle on when everything above dies): decode ratio ~1.0,
  // gap frames 0-2 per window.
  double health_decode_recovery_ratio = 0.90;
  uint32_t health_recovery_max_incomplete_window = 1;
  double health_recovery_share = 0.90;
  // How long all of the healthy bars have to hold before the bandwidth
  // ladder may climb again. A dead phase costs ~2-3 s (window fill plus
  // the ladder's own detection), so the recovery dwell is set at ~3x that:
  // one climb-back probe can cost at most ~25% of the session's display,
  // and a loss level where the rung above keeps dying ends up parked at
  // the rung that lives.
  int health_recovery_dwell_ms = 8000;
  // Early release of the hold above: when the recovery bars hold AND the
  // budget no longer pays for the rung the episode gave up, the hold
  // releases after this long instead of the full dwell. The hold's job is
  // to keep the ladder from pricing itself back into the rung that died -
  // "the budget the sickness happened under". Once the budget itself has
  // fallen under that rung's need, the bandwidth ladder is its own gate: a
  // step up cannot happen before the budget recovers past the need, and
  // when it does, the loss that killed the rung is gone too. A budget that
  // still pays for the dead rung keeps the hold for the full dwell, so
  // the protection is untouched exactly when the rung could actually be
  // retaken. Measured on the sweep's startup collapse (4k dies on a 9
  // Mbps uplink ~2.8 s in, the hold then sat 13.2 s while the recovery
  // clock was reset by probe bursts): with the early release the display
  // parks at the rung the budget can carry within ~2.5 s and climbs when
  // the wire widens, at the same sub-1.5 s latency the budget ladder has
  // everywhere else.
  int health_hold_release_ms = 500;
  // Windows smaller than this many frames carry too little evidence; the
  // health input reads as unknown until the receiver released this many
  // frames in its window.
  uint32_t health_min_window_frames = 20;
  // The carried frame rate bar (M6-3): only sessions whose capture
  // started above `fps_hold_floor` read it (the same display-first
  // switch as the fps protection; 0 turns it off). A rung whose
  // delivered frame rate stays under `realized_fps_ratio` of its claim
  // for `realized_down_dwell_ms` is given up - resolution first while
  // there is resolution above 720p to give, the fps rung otherwise.
  // After any rung move the check is off for `realized_settle_ms` (the
  // encoder restart and its keyframe burst read as a low rate), and the
  // resolution ladder may not climb for `realized_reclaim_ms` - the
  // swing that follows the step would otherwise price the rung straight
  // back into the next famine.
  double realized_fps_ratio = 0.85;
  int realized_down_dwell_ms = 1000;
  int realized_settle_ms = 2000;
  int realized_reclaim_ms = 10000;
  // A resolution rung a health or carried downgrade gave up stays
  // unclimbed for this long, doubling per repeated downgrade of the same
  // rung (capped at 2 minutes; strikes reset when the rung went 2
  // minutes without being given up). The same display-first switch as
  // above gates it; 0 turns it off. Without it a carried step is a 10 s
  // round trip - the swing that follows would climb straight back into
  // the next downgrade.
  int rung_backoff_ms = 30000;
  // Manual mode: keep this resolution and only adapt the bitrate.
  std::optional<VideoResolution> fixed_resolution;  // False pins the framerate at `start_fps` (the control runs of the fps
  // ladder use this): the bitrate and the resolution still follow the
  // budget, but the fps ladder is off.
  bool adapt_fps = true;
  // The framerate the session starts at (`--fps` of the harness). The fps
  // ladder never rises above it; without a budget forcing a change the
  // target stays at this value.
  int start_fps = 30;
  // Transmitted peak the 4k step is priced against: a step up to 4k only
  // happens when the budget the peak allows still pays for 4k at
  // `start_fps`, so the policy cannot walk into a rung the transmit cap
  // then starves back down.
  int transmitted_peak_kbps = kMax4kPeakBitrateKbps;
};

// Why a resolution rung moved: the budget paid for the next rung, or
// stopped paying for this one, the receiver's frame health forced it, it
// was given up to keep the framerate above the floor (the fps
// protection), or the wire carried less than the rung showed (kCarried -
// the delivered frame rate is evidence only ever against a rung).
enum class QualityChangeReason {
  kBudgetUp,
  kBudgetDown,
  kHealth,
  kFpsProtection,
  kFpsTrade,
  kCarried,
};

// Why an fps rung moved: the famine outlasted dwell + confirm, it
// collapsed under the resolution's own margin (immediate), the
// consecutive surplus windows filled, the delivered frame rate fell
// under what the rung claimed (kCarried), or the resolution was traded
// one rung down for a framerate the display-first session was asked for
// (kFpsTrade - one encoder restart, both rungs).
enum class FpsChangeReason {
  kFamine,
  kCollapse,
  kSurplus,
  kFpsProtection,
  kFpsTrade,
  kCarried,
};

// Names for the change reasons, as the reports and the demo JSON export
// them (see `FpsChange::reason` / `QualityChange::reason`).
const char* FpsChangeReasonName(FpsChangeReason reason);
const char* QualityChangeReasonName(QualityChangeReason reason);

struct QualityChange {
  Timestamp at;
  VideoResolution from;
  VideoResolution to;
  int usable_kbps;
  // Evidence: the filtered budget of the tick that moved the rung, and
  // why. A downgrade leaves nothing on the wire to explain it.
  int budget_kbps = 0;
  QualityChangeReason reason = QualityChangeReason::kBudgetDown;
  // For a kCarried move: the delivered frame rate the decision read.
  // -1 for every other reason.
  int delivered_fps = -1;
};

// One rung the fps ladder gave up or climbed, with the budget it decided
// on: a downgrade leaves nothing on the wire to explain it, so the policy
// records why (see the `fps rung:` lines of the harness report).
struct FpsChange {
  Timestamp at;
  int from;
  int to;
  int usable_kbps;
  int budget_kbps;
  // Media need of the rung given up (down) or taken (up) at the current
  // resolution, and the overhead (parity + rtx + control) the budget was
  // priced against this tick: the two numbers the decision compared.
  int need_kbps = 0;
  int overhead_kbps = 0;
  FpsChangeReason reason = FpsChangeReason::kFamine;
  // For a kCarried move: the delivered frame rate the decision read.
  // -1 for every other reason.
  int delivered_fps = -1;
};

// Stateful "automatic mode": follows the usable bandwidth of the path set
// up and down the 720p -> 1080p -> 1440p -> 4K steps, and down and up the
// fps ladder of the policy comment, with hysteresis. In manual mode
// (`fixed_resolution`) the resolution and the framerate stay at their start
// values and only the bitrate follows the budget.
class QualityController {
 public:
  explicit QualityController(QualityControllerConfig config = {});

  // Feeds the bandwidth the paths can carry right now, and optionally the
  // frame health the peer reported. An absent share - no report yet, or the
  // last one stale - is neither health nor sickness: no downgrade and no
  // recovery progress on this tick. `fps_ladder_ready` is false while the
  // media is not flowing (no path is up yet): the usable bandwidth is not
  // a measurement then, so the fps ladder holds its rung and its timers -
  // the resolution ladder above still runs.
  const QualityTarget& Update(int usable_kbps,
                              int overhead_kbps,
                              Timestamp now,
                              const std::optional<ReceiveHealthInput>&
                                  receive_health = std::nullopt,
                              bool fps_ladder_ready = true,
                              int delivered_fps = -1,
                              bool budget_known = true);

  const QualityTarget& target() const { return target_; }
  // The filtered media budget this tick's switch decisions read (the ~200
  // ms EMA of the raw samples). Evidence for the rung decisions: the raw
  // budget the bitrate follows moves within a tick, the rungs see this.
  int filtered_budget_kbps() const {
    return filtered_budget_kbps_;
  }
  // True when more bandwidth would raise quality, which tells the path
  // controller to keep looking for spare capacity.
  bool bandwidth_limited() const { return bandwidth_limited_; }
  // Set from the first health driven downgrade until the share has proven
  // healthy again for `health_recovery_dwell_ms`. While it is on, the
  // bandwidth ladder may not climb.
  bool health_hold() const { return health_hold_; }
  // True while the momentary-blackout hold of the ladders is on (no
  // budget evidence at all; see `Update`'s `budget_known`).
  bool blackout_hold() const { return blackout_hold_; }
  // How long the resolution rung stays unclimbed after a downgrade gave
  // it up, and the strike count behind it (for the report).
  int64_t rung_backoff_remaining_ms(VideoResolution resolution,
                                    Timestamp now) const;
  const std::vector<QualityChange>& changes() const { return changes_; }
  const std::vector<FpsChange>& fps_changes() const { return fps_changes_; }

 private:
  const QualityControllerConfig config_;
  VideoResolution resolution_ = VideoResolution::k1080p;
  int fps_ = 30;
  QualityTarget target_;
  Timestamp higher_since_ = Timestamp::MinusInfinity();
  Timestamp under_fps_margin_since_ = Timestamp::MinusInfinity();
  // Famine latch: set from the first confirmed fps downgrade of a famine
  // (dwell + confirm held), cleared once the budget has held back above
  // the margin for `fps_famine_over_ms`. While it is on, the next rungs
  // wait only the dwell - a famine that is already confirmed does not
  // have to prove itself again to shed the next rung.
  bool famine_confirmed_ = false;
  Timestamp famine_over_since_ = Timestamp::MinusInfinity();
  // The surplus windows of the fps climb: the window in progress
  // (`fps_up_window_start_`) and how many full ones have filled. One
  // update without the surplus restarts both.
  Timestamp fps_up_window_start_ = Timestamp::MinusInfinity();
  int fps_up_windows_ = 0;
  // The trade's own confirm windows, same shape as the climb's: a
  // shortfall restarts the count.
  Timestamp fps_trade_window_start_ = Timestamp::MinusInfinity();
  int fps_trade_windows_ = 0;
  // The fps protection: since when the famine has asked for a resolution
  // rung instead of the framerate (`fps_protection_since_`), and how
  // long the rung it gave up stays unclimbed
  // (`fps_protection_hold_until_`).
  Timestamp fps_protection_since_ = Timestamp::MinusInfinity();
  Timestamp fps_protection_hold_until_ = Timestamp::MinusInfinity();
  // Receive health timers: since when the share has been under the
  // downgrade bar (`unhealthy_since_`), and since when it has been over the
  // recovery bar (`healthy_since_`, only counted while the hold is on).
  Timestamp unhealthy_since_ = Timestamp::MinusInfinity();
  Timestamp healthy_since_ = Timestamp::MinusInfinity();
  bool health_hold_ = false;
  // The hold episode: the highest resolution rung the health evidence gave
  // up since the hold set (the rung a recovery would climb back into), and
  // since when the release condition of `health_hold_release_ms` has held.
  std::optional<VideoResolution> hold_rung_;
  Timestamp hold_release_since_ = Timestamp::MinusInfinity();
  // The carried frame rate bar (see `realized_fps_ratio` in the config):
  // since when the delivered rate has been under the bar, when the next
  // check may run (settle after any rung move), and how long the
  // resolution ladder may not climb (the reclaim after a carried step).
  Timestamp realized_low_since_ = Timestamp::MinusInfinity();
  Timestamp realized_settle_until_ = Timestamp::MinusInfinity();
  Timestamp realized_reclaim_until_ = Timestamp::MinusInfinity();
  // Rung backoff: how long a resolution rung a downgrade gave up stays
  // unclimbed, the strikes behind it and when the last strike was.
  std::map<VideoResolution, Timestamp> rung_backoff_until_;
  std::map<VideoResolution, int> rung_strikes_;
  std::map<VideoResolution, Timestamp> rung_last_strike_at_;
  // The momentary-blackout hold (`budget_known == false`).
  bool blackout_hold_ = false;
  // The ~200 ms exponential average of the media budget samples, seeded
  // from the first sample; -1 until then.
  double filtered_media_budget_kbps_ = -1.0;
  int filtered_budget_kbps_ = 0;
  Timestamp last_update_ = Timestamp::MinusInfinity();
  bool bandwidth_limited_ = true;
  std::vector<QualityChange> changes_;
  std::vector<FpsChange> fps_changes_;

  // Bars `rung` after a downgrade gave it up (see `rung_backoff_ms`).
  void BanRung(VideoResolution rung, Timestamp now);
  bool RungBanned(VideoResolution rung, Timestamp now) const;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_QUALITY_POLICY_H_
