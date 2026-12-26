/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_controller.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <utility>

#include "api/transport/bandwidth_usage.h"
#include "modules/congestion_controller/goog_cc/trendline_estimator.h"
#include "modules/multipath/path_selector.h"
#include "modules/multipath/path_stability.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {
namespace multipath {

namespace {
// Estimate writes at verbose level: why a capacity estimate moved, with the
// queue delay and loss the decision read. Costs a level check per write
// and nothing when verbose logging is off.
void TraceEstimate(const std::string& id,
                   const char* cause,
                   int from,
                   int to,
                   Timestamp now,
                   int queue_delay_ms,
                   double loss_ratio) {
  if (from == to) {
    return;
  }
  RTC_LOG(LS_VERBOSE) << "EST t=" << now.ms() << "ms " << id << " " << cause
                      << " " << from << "->" << to << " qdelay="
                      << queue_delay_ms << " loss=" << loss_ratio;
}
}  // namespace
namespace {

constexpr TimeDelta kRttBaseWindow = TimeDelta::Seconds(5);
constexpr TimeDelta kLossFloorWindow = TimeDelta::Seconds(4);
constexpr TimeDelta kReportHistory = TimeDelta::Seconds(3);
constexpr TimeDelta kSendHistory = TimeDelta::Seconds(2);
constexpr TimeDelta kFeedbackDeadForRetry = TimeDelta::Millis(250);
constexpr TimeDelta kProbeRetryDelay = TimeDelta::Millis(400);
constexpr TimeDelta kDirectRecoverTime = TimeDelta::Seconds(3);
constexpr TimeDelta kCoOveruseMemory = TimeDelta::Seconds(2);
constexpr double kRttEwmaGain = 0.2;
constexpr double kJitterGain = 1.0 / 16.0;
constexpr int kAckedShortMs = 60;
// What share of a delivered probe step's measurement the estimate keeps.
// A connect probe's 0.97 is the founding value. A growth step keeps 0.90
// (M8): the growth step exists to find room above the estimate, and its
// measurement is taken with the probe's own burst draining behind it -
// reading it at 97% parks the estimate right on the link, where the next
// step, the parity burst and the keyframe all fight for the same wire.
constexpr double kConnectProbeKeepShare = 0.97;
constexpr double kGrowthProbeKeepShare = 0.90;
// The delivery window a refused re-ask's verdict reads its peak from (see
// `PeakDeliveredKbps`): short enough to sit inside the quiet stretch
// before the step's own burst shadows the reports, long enough to span
// two reports.
constexpr int kRefusedReaskWindowMs = 50;
// The window pair of the overdrive sighting: what the group pushed over
// 300 ms against what came through over the same 300 ms, aligned for the
// round trip.
constexpr int kOverdriveWindowMs = 300;
// The queue growth a group probe step may leave behind and still count
// as a capacity measurement: past this the step measured the buffer
// behind the link, and its verdict is a non-answer.
constexpr int kGroupProbeQueueGrowthMs = 15;
constexpr int kAckedMidMs = 150;
constexpr int kSentWindowMs = 100;
constexpr int kMinLossSamples = 10;
constexpr int kMaxProbeEvalDefers = 5;
constexpr int kBelowBandTicks = 3;
constexpr int kSustainedOveruses = 4;
// The scheduler counters turn into rates over this long a window: the
// counter rate is the average over the window, not an exponential average
// of per tick deltas. A same millisecond second sample has zero span and
// used to divide by it (inf, then a wrap into ~1e9 kbps after the int
// truncation); a parity burst used to ride the short per tick span as a
// ~25 Mbps spike. Spread over the window, the same burst is ~4 Mbps for
// one window.
constexpr int64_t kCounterWindowMs = 500;
constexpr int64_t kCounterMinSpanMs = 100;
// A growth probe only starts while the path's own queue delay is below
// this: a deep queue says the link is already carrying what the set asked
// of it, and the probe would only deepen it.
constexpr int kGrowthProbeQueueDelayMs = 20;
// Queue delay above which a path counts as congested even without loss or
// a delay trend: a queue this much deeper than its own floor is filling.
constexpr int kCongestedQueueDelayMs = 30;
// Safety ceiling for a shared bottleneck cap: the selected set is sized for
// `kSelectedPathCount` paths at the ceiling rate.
constexpr int64_t kMaxGroupCapKbps =
    static_cast<int64_t>(kSelectedPathCount) * kMaxPathBandwidthKbps;

// Union find over path indexes, without path compression (read only).
int GroupRoot(const std::vector<int>& parent, int node) {
  while (parent[node] != node) {
    node = parent[node];
  }
  return node;
}
// Same, compressing the path so later lookups stay cheap.
int GroupRootCompress(std::vector<int>& parent, int node) {
  while (parent[node] != node) {
    parent[node] = parent[parent[node]];
    node = parent[node];
  }
  return node;
}

TimeDelta Ms(int ms) {
  return TimeDelta::Millis(ms);
}

Timestamp MsAfter(Timestamp now, int ms) {
  return now + Ms(ms);
}

}  // namespace

PathController::PathController(PathControllerConfig config,
                               const FieldTrialsView* field_trials,
                               Sink* sink)
    : config_(config), field_trials_(field_trials), sink_(sink),
      quality_(config.quality) {
  RTC_DCHECK(field_trials_);
  RTC_DCHECK(sink_);
  RTC_DCHECK_GE(config.handshake_round_trips, 1);
  RTC_DCHECK(!config.connect_probe_steps.empty());
}

PathController::~PathController() = default;

auto PathController::Find(const std::string& path_id) -> PathRuntime* {
  for (const auto& path : paths_) {
    if (path->id == path_id) {
      return path.get();
    }
  }
  return nullptr;
}

size_t PathController::IndexOf(const PathRuntime& path) const {
  for (size_t i = 0; i < paths_.size(); ++i) {
    if (paths_[i].get() == &path) {
      return i;
    }
  }
  RTC_DCHECK_NOTREACHED();
  return 0;
}

void PathController::AddCandidate(const std::string& path_id, bool is_direct) {
  RTC_DCHECK(Find(path_id) == nullptr);
  auto path = std::make_unique<PathRuntime>();
  path->id = path_id;
  path->is_direct = is_direct;
  path->trend = std::make_unique<TrendlineEstimator>(*field_trials_, nullptr);
  if (is_direct) {
    RTC_DCHECK(!direct_id_.has_value());
    direct_id_ = path_id;
  }
  paths_.push_back(std::move(path));
  group_parent_.push_back(static_cast<int>(paths_.size()) - 1);
}

void PathController::Start(Timestamp now) {
  started_ = true;
  started_at_ = now;
  for (const auto& path : paths_) {
    if (path->retired) {
      continue;
    }
    path->phase = PathPhase::kHandshaking;
    path->hs_step = 0;
    path->hs_started = now;
    StartHandshakeStep(*path, now);
  }
}

void PathController::StartPath(const std::string& path_id, Timestamp now) {
  PathRuntime* path = Find(path_id);
  if (!path || path->retired || path->phase != PathPhase::kIdle) {
    return;
  }
  if (!started_) {
    return;  // `Start` begins it with the rest.
  }
  path->phase = PathPhase::kHandshaking;
  path->hs_step = 0;
  path->hs_started = now;
  StartHandshakeStep(*path, now);
}

void PathController::SetPathQuota(const std::string& path_id, int quota_kbps) {
  PathRuntime* path = Find(path_id);
  if (!path) {
    return;
  }
  path->quota_kbps = std::max(0, quota_kbps);
}

void PathController::SetTotalQuotaKbps(int quota_kbps) {
  total_quota_kbps_ = std::max(0, quota_kbps);
}

void PathController::RetirePath(const std::string& path_id,
                                Timestamp /*now*/) {
  PathRuntime* path = Find(path_id);
  if (!path || path->retired) {
    return;
  }
  path->retired = true;
  path->quota_kbps = 0;
  path->probing = false;
  path->probe_rate_kbps = 0;
  path->active = false;
  path->active_since = Timestamp::MinusInfinity();
  path->rate_kbps = 0;
  path->phase = PathPhase::kRetired;
}

void PathController::RevivePath(const std::string& path_id, int quota_kbps) {
  PathRuntime* path = Find(path_id);
  if (!path) {
    return;
  }
  path->retired = false;
  path->quota_kbps = std::max(0, quota_kbps);
  if (path->phase == PathPhase::kRetired) {
    path->phase = PathPhase::kIdle;
  }
}

void PathController::StartHandshakeStep(PathRuntime& path, Timestamp now) {
  path.hs_next_send = MsAfter(now, config_.handshake_retry_ms);
  sink_->SendHandshake(path.id, path.hs_step,
                       static_cast<uint8_t>(config_.handshake_round_trips));
}

int PathController::HandshakeTimeoutMs(const PathRuntime& path) const {
  // The whole handshake is `handshake_round_trips` message round trips, so
  // a far path needs proportionally more than the default, which is sized
  // for the close ones. Without this, every relay behind the first RTT band
  // would fail its handshake forever and stay out of the pool.
  const int64_t rtt =
      path.have_rtt ? static_cast<int64_t>(path.rtt_ms) : config_.default_rtt_ms;
  return std::max<int64_t>(
      config_.handshake_timeout_ms,
      config_.handshake_round_trips * (rtt * 3 / 2 + 40));
}

void PathController::OnHandshakeAck(const std::string& path_id,
                                    const HandshakeMessage& message,
                                    Timestamp now) {
  PathRuntime* path = Find(path_id);
  if (!path || path->phase != PathPhase::kHandshaking) {
    return;
  }
  path->last_feedback = now;
  path->feedback_alive = true;
  if (message.step != path->hs_step) {
    return;  // A late duplicate of a step that already went through.
  }
  ++path->hs_step;
  if (path->hs_step >= config_.handshake_round_trips) {
    if (path->known_capacity_kbps >= config_.path_rate_floor_kbps) {
      // The path was up before: use what it carried last time right away
      // and let the next probe correct it.
      path->phase = PathPhase::kReady;
      path->capacity_kbps = path->known_capacity_kbps;
      path->probing = false;
      path->probe_deferred = false;
      path->ready_at = now;
      path->next_probe_time = Timestamp::MinusInfinity();
    } else if (RunningConnectProbes() < config_.max_connect_probes) {
      path->probe_deferred = false;
      BeginProbe(*path, now);
    } else {
      // Another path is measuring the same link right now; waiting for a
      // slot keeps this measurement from coming back as a fraction of the
      // link. `MaintainProbes` starts the probe when a slot frees up.
      path->probe_deferred = true;
      path->next_probe_time = MsAfter(now, 10);
    }
  } else {
    StartHandshakeStep(*path, now);
  }
}

int PathController::RunningConnectProbes() const {
  int count = 0;
  for (const auto& owned : paths_) {
    if (owned->probing && owned->connect_probe) {
      ++count;
    }
  }
  return count;
}

int PathController::RunningGrowthProbes() const {
  int count = 0;
  for (const auto& owned : paths_) {
    if (owned->probing && !owned->connect_probe) {
      ++count;
    }
  }
  return count;
}

bool PathController::GrowthFlightInGroup(int root) const {
  if (root < 0) {
    return false;
  }
  for (const auto& owned : paths_) {
    const PathRuntime& path = *owned;
    if (path.probing && !path.connect_probe &&
        GroupRoot(group_parent_,
                  static_cast<int>(IndexOf(path))) == root) {
      return true;
    }
  }
  return false;
}

void PathController::BookGrowthProbeSlot(const PathRuntime& path,
                                         Timestamp now) {
  // The step, the wait for the reports that judge it, and a cooldown: the
  // next path may ask only after this one had its answer.
  next_growth_probe_not_before_ =
      MsAfter(now, config_.probe_duration_ms + config_.probe_settle_ms +
                       RttMs(path) + config_.probe_cooldown_ms);
}

void PathController::BeginProbe(PathRuntime& path, Timestamp now) {
  path.phase = PathPhase::kProbing;
  path.probing = true;
  path.connect_probe = true;
  path.probe_steps = config_.connect_probe_steps;
  path.probe_step = 0;
  path.capacity_kbps = 0;
  path.below_band_ticks = 0;
  path.hold_until = Timestamp::MinusInfinity();
  StartProbeStep(path, now);
}

void PathController::StartProbeStep(PathRuntime& path, Timestamp now) {
  const ProbeStep& step = path.probe_steps[path.probe_step];
  path.probe_rate_kbps =
      std::min(step.rate_kbps, config_.path_rate_ceiling_kbps);
  path.probe_step_start = now;
  path.probe_step_end = MsAfter(now, step.duration_ms);
  path.probe_sent_before = path.total_probe_bytes;
  path.probe_first_sent = Timestamp::MinusInfinity();
  path.probe_eval_defers = 0;
  // How long the step takes to arrive at the far end: the sender emits it
  // over `duration_ms`, and a link slower than the step rate then spreads
  // the burst over its own serialization, which is the step scaled by
  // rate / capacity. The verdict only waits this long before it reads the
  // reports - the rate itself is read over the step duration (see
  // `EvaluateProbeStep`), where a link that keeps up with the step pace
  // delivers the whole burst. The capacity is only known up to the
  // estimate, so the link's floor stands in for a path that has not been
  // measured yet.
  path.probe_step_ser_ms = static_cast<int>(
      std::min<int64_t>(step.duration_ms,
                        step.duration_ms * std::max<int64_t>(1, path.probe_rate_kbps) /
                            std::max(path.capacity_kbps, BackoffFloorKbps())));
  const int64_t ser_ms = path.probe_step_ser_ms;
  // Reports that cover the step have arrived one round trip after it ended,
  // plus a report interval. A link that queues the step also delays the
  // reports by the queue, and judging the step before its bytes have left
  // that queue would read the pre-probe backlog as the answer.
  path.probe_step_eval =
      MsAfter(path.probe_step_end,
              ser_ms + RttMs(path) + config_.probe_settle_ms +
                  path.queue_delay_ms);
}

void PathController::EvaluateProbeStep(PathRuntime& path, Timestamp now) {
  const int64_t rtt = RttMs(path);
  const int64_t begin_ms = path.probe_step_start.ms() + rtt;
  const int64_t end_ms = path.probe_step_end.ms() + rtt;
  // The verdict needs a report that covers the whole window. One lost
  // report must not read as a dead probe; wait for the next one.
  if ((path.reports.empty() || path.reports.back().time_ms < end_ms) &&
      path.probe_eval_defers < kMaxProbeEvalDefers) {
    ++path.probe_eval_defers;
    path.probe_step_eval = MsAfter(now, 15);
    return;
  }
  // Probe padding only: the media a path happens to carry in the same
  // window is not evidence about the probe, and pricing it in would make
  // the verdict of a busy path read better than the verdict of a quiet
  // one.
  const double bytes = std::max(0.0, ReceivedBytesAt(path, end_ms, true) -
                                          ReceivedBytesAt(path, begin_ms, true));
  // What the step actually emitted. The scheduler gives media priority
  // over probe padding, so on a path that carries media near its estimate
  // the step may not get its burst out within its own duration: the bytes
  // that did go out measure the media's leftover, not the link, and a
  // verdict read from them would cut the estimate the path's own
  // saturation had proven. A step that did not emit most of what it asked
  // is inconclusive - the estimate stays where the wire evidence put it
  // and the probe tries again after its cooldown.
  const uint64_t emitted_bytes =
      path.total_probe_bytes - path.probe_sent_before;
  // What the step asked for over the window the scheduler actually had the
  // step rate: the rate reaches the scheduler on the next control tick
  // after `StartProbeStep`, so the first ~10 ms of a step emit nothing
  // even on an idle path. Without this window the connect probes of fresh
  // paths (which have no estimate to prime the scheduler with) read as
  // inconclusive every time, and the path entered the selection with an
  // estimate of 0 - which the 2-10 Mbps band then evicted in a connect,
  // evict, re-handshake loop.
  const int64_t asked_window_ms = path.probe_first_sent.IsMinusInfinity()
                                      ? path.probe_steps[path.probe_step]
                                            .duration_ms
                                      : (path.probe_step_end -
                                         std::max(path.probe_step_start,
                                                  path.probe_first_sent)).ms();
  const uint64_t asked_bytes =
      static_cast<uint64_t>(path.probe_rate_kbps) *
      std::max<int64_t>(0, asked_window_ms) / 8;
  if (emitted_bytes * 5 < asked_bytes * 4) {
    RTC_LOG(LS_VERBOSE) << "PROBE skip t=" << now.ms() << "ms " << path.id
                        << " step=" << path.probe_step
                        << " emitted=" << emitted_bytes
                        << " asked=" << asked_bytes
                        << " rate=" << path.probe_rate_kbps
                        << " connect=" << (path.connect_probe ? 1 : 0);
    ++path.probe_step;
    if (path.probe_step >= path.probe_steps.size()) {
      FinishProbe(path, now);
    } else {
      StartProbeStep(path, now);
    }
    return;
  }
  const auto [expected0, received0] = ReportCountersAt(path, begin_ms);
  const auto [expected1, received1] = ReportCountersAt(path, end_ms);
  const int duration_ms = path.probe_steps[path.probe_step].duration_ms;
  double loss = 0;
  const double expected = expected1 - expected0;
  if (expected >= kMinLossSamples) {
    loss = std::clamp((expected - (received1 - received0)) / expected, 0.0, 0.6);
  }
  // Delivered over the arrival window. The step is emitted at its own pace,
  // so the burst reaches the far end inside the step duration whenever the
  // link keeps up with it - which is exactly the case a growth step has to
  // judge - and the bytes collected over that window divided by it are the
  // step's rate. On a slower link the tail is still in flight when the
  // window closes, and the bytes that did get through divided by the same
  // window are the link's rate, not the step's.
  //
  // The old verdict divided by `duration_ms + probe_step_ser_ms` while it
  // still collected the bytes over the duration alone. `ser_ms` is the
  // serialization the step predicted from the current estimate, so it grows
  // exactly when the step asks above the estimate - the only step that can
  // grow the estimate - and the divisor read up to twice the arrival
  // window: every growth probe came back at half the link, failed the
  // success bar and left the estimate where it was. From there the set
  // could not measure its way back up: the ambient growth only runs while
  // the media happens to saturate the path, so after a congested phase (or
  // after the fps ladder cut the demand) the drain stayed at the backoff
  // floor and the quality ladder settled rungs below what the paths
  // carried.
  const int delivered_kbps =
      static_cast<int>(bytes * 8 / std::max(1, duration_ms));
  // Capacity on the wire: what got through, plus what random loss took.
  const int capacity_kbps =
      static_cast<int>(delivered_kbps / (1.0 - loss));
  const bool delivered = capacity_kbps >=
                         config_.probe_success_ratio * path.probe_rate_kbps;
  if (delivered) {
    const int grown = std::max(
        path.capacity_kbps,
        std::min(config_.path_rate_ceiling_kbps,
                 static_cast<int>(capacity_kbps *
                                  (path.connect_probe ? kConnectProbeKeepShare
                                                      : kGrowthProbeKeepShare))));
    TraceEstimate(path.id, "probe-ok", path.capacity_kbps, grown, now, path.queue_delay_ms, path.loss_ratio);
    path.capacity_kbps = grown;
    path.known_capacity_kbps = path.capacity_kbps;
    // The probe leaves its own queue behind, and the first echoes through
    // the draining queue would read as congestion: hold the backoff off
    // for as long as a failed probe would be held, or the estimate the
    // probe just proved is taken away again before it is used.
    path.hold_until =
        MsAfter(now, config_.backoff_hold_rtt_multiples * RttMs(path) + 50);
  } else {
    // The step overloaded the path: what arrived is what it carries. The
    // bytes the window caught did get through, so loss corrected they are
    // a lower bound on the wire rate - a failed step that delivered more
    // than the current estimate holds is positive evidence and raises the
    // estimate to what it proved. Without this a growth step whose bar the
    // link misses by a little (the step asks 2.5x the estimate) would
    // throw the measurement away and the estimate would only ever move by
    // the ambient creep of a saturated path. A step that fails because the
    // rest of the set was using the same link reads what was left over,
    // never more than the path carries, so the estimate stays inside the
    // usable band either way; a path that really cannot carry the band is
    // written off by the sustained overload rule while it is in use.
    const int measured = std::max(config_.path_rate_floor_kbps, capacity_kbps);
    TraceEstimate(path.id, "probe-fail", path.capacity_kbps,
                  std::clamp(measured, BackoffFloorKbps(),
                             config_.path_rate_ceiling_kbps),
                  now, path.queue_delay_ms, path.loss_ratio);
    path.capacity_kbps =
        std::clamp(measured, BackoffFloorKbps(), config_.path_rate_ceiling_kbps);
    path.known_capacity_kbps = path.capacity_kbps;
    path.hold_until =
        MsAfter(now, config_.backoff_hold_rtt_multiples * RttMs(path) + 50);
  }
  ++path.probe_step;
  if (!delivered || path.probe_step >= path.probe_steps.size()) {
    FinishProbe(path, now);
    return;
  }
  StartProbeStep(path, now);
}

void PathController::FinishProbe(PathRuntime& path, Timestamp now) {
  path.probing = false;
  path.probe_rate_kbps = 0;
  path.known_capacity_kbps = path.capacity_kbps;
  // Start the delay detector over: a probe that overloaded the path left
  // it a rising delay trend that is already being paid for.
  path.trend = std::make_unique<TrendlineEstimator>(*field_trials_, nullptr);
  path.previous_ping_send = Timestamp::MinusInfinity();
  path.previous_echo_arrival = Timestamp::MinusInfinity();
  // A connect probe is followed by the next attempt after the short
  // cooldown. A growth probe of an active path runs at most once per round
  // trip window: at the cadence of the short cooldown a probing path spends
  // a third of its time pushing bursts onto the link it shares with the
  // rest of the set.
  path.next_probe_time =
      MsAfter(now, path.connect_probe ? config_.probe_cooldown_ms
                                      : kProbeRetryDelay.ms());
  if (path.connect_probe) {
    path.connect_probe = false;
    path.phase = PathPhase::kReady;
    path.ready_at = now;
  }
}

int PathController::RttMs(const PathRuntime& path) const {
  return path.have_rtt ? static_cast<int>(path.rtt_ms) : config_.default_rtt_ms;
}

void PathController::OnPingEcho(const std::string& path_id,
                                const PingEchoMessage& message,
                                Timestamp now) {
  PathRuntime* path = Find(path_id);
  if (!path || message.send_time_us > now.us()) {
    return;
  }
  const double rtt_ms =
      std::clamp((now.us() - message.send_time_us) / 1000.0, 1.0, 3000.0);
  if (path->have_rtt) {
    path->jitter_ms +=
        kJitterGain * (std::abs(rtt_ms - path->previous_rtt_ms) - path->jitter_ms);
  }
  path->previous_rtt_ms = rtt_ms;
  path->rtt_ms = path->have_rtt ? (1.0 - kRttEwmaGain) * path->rtt_ms +
                                      kRttEwmaGain * rtt_ms
                                : rtt_ms;
  path->have_rtt = true;
  path->rtt_history.emplace_back(now.ms(), rtt_ms);
  while (!path->rtt_history.empty() &&
         now.ms() - path->rtt_history.front().first > kRttBaseWindow.ms()) {
    path->rtt_history.pop_front();
  }
  path->base_rtt_ms = std::numeric_limits<double>::max();
  for (const auto& sample : path->rtt_history) {
    path->base_rtt_ms = std::min(path->base_rtt_ms, sample.second);
  }
  path->queue_delay_ms =
      std::max(0, static_cast<int>(path->rtt_ms - path->base_rtt_ms));

  // Feed the GoogCC delay detector with the round trip change since the
  // previous echo. It reports overuse while the delay keeps growing, which
  // is a queue filling up, and stays quiet when the delay only changed once
  // (a route change) or when packets are lost at random.
  if (path->previous_echo_arrival.IsFinite()) {
    const double send_delta_ms =
        (message.send_time_us - path->previous_ping_send.us()) / 1000.0;
    const double arrival_delta_ms =
        (now - path->previous_echo_arrival).ms();
    if (send_delta_ms > 0 && arrival_delta_ms > 0) {
      path->trend->Update(arrival_delta_ms, send_delta_ms,
                          message.send_time_us / 1000, now.ms(), 0, true);
    }
  }
  path->previous_ping_send = Timestamp::Micros(message.send_time_us);
  path->previous_echo_arrival = now;
  path->last_feedback = now;
  path->feedback_alive = true;
}

void PathController::OnReport(const std::string& path_id,
                              const PathReportMessage& message,
                              Timestamp now) {
  PathRuntime* path = Find(path_id);
  if (!path) {
    return;
  }
  if (!path->reports.empty() &&
      message.expected < path->reports.back().expected) {
    // The peer restarted its accounting for this path.
    path->reports.clear();
  }
  path->reports.push_back({now.ms(), message.received_bytes,
                           message.probe_bytes, message.expected,
                           message.received});
  path->report_expected = message.expected;
  path->report_received = message.received;
  while (!path->reports.empty() &&
         now.ms() - path->reports.front().time_ms > kReportHistory.ms()) {
    path->reports.pop_front();
  }
  path->last_feedback = now;
  path->feedback_alive = true;
}

void PathController::OnFrameHealth(const FrameHealthMessage& message,
                                   Timestamp now) {
  // An endpoint that never received a frame reports an empty window. That
  // is no evidence of health and none of sickness - the media sender's own
  // reassembler reads exactly this, and its messages must not overwrite
  // the peer's real ones.
  if (message.frames_released == 0) {
    return;
  }
  // Every active path carries the same cumulative counters, so a sample
  // that does not advance on the freshest one is a duplicate or arrived
  // late on a slower path.
  if (receive_health_at_.IsFinite() &&
      message.frames_released <= receive_health_sample_) {
    return;
  }
  receive_health_sample_ = message.frames_released;
  receive_health_.health_share =
      static_cast<double>(message.health_per_mille) / 1000.0;
  receive_health_.window_frames = message.window_frames;
  receive_health_.incomplete_window = message.incomplete_window;
  receive_health_.incomplete_run = message.incomplete_run;
  receive_health_.delay_spread_ms = message.delay_max_ms - message.delay_min_ms;
  receive_health_.pli_window = message.pli_window;
  receive_health_.decode_ratio = message.decode_per_mille == 0xFFFF
                                     ? -1.0
                                     : static_cast<double>(message.decode_per_mille) / 1000.0;
  receive_health_at_ = now;
  // The delivered frame rate read below: (time, cumulative frames
  // released) samples, the 1.5 s ring the release window reads.
  released_history_.emplace_back(now.ms(), message.frames_released);
  while (!released_history_.empty() &&
         now.ms() - released_history_.front().first > 1500) {
    released_history_.pop_front();
  }
}

std::optional<ReceiveHealthInput> PathController::ReceiveHealth(
    Timestamp now) const {
  if (receive_health_at_.IsFinite() &&
      now - receive_health_at_ <= Ms(config_.receive_health_stale_ms)) {
    return receive_health_;
  }
  // Nothing fresh: no evidence, which the policy reads as neither health
  // nor sickness.
  return std::nullopt;
}

void PathController::OnSent(const std::string& path_id,
                            size_t wire_bytes,
                            Timestamp now) {
  PathRuntime* path = Find(path_id);
  if (!path) {
    return;
  }
  path->total_sent_bytes += wire_bytes;
  RecordSent(path, wire_bytes, now);
}

void PathController::OnProbeSent(const std::string& path_id,
                                 size_t wire_bytes,
                                 Timestamp now) {
  PathRuntime* path = Find(path_id);
  if (!path) {
    return;
  }
  // Probe bytes raise both totals, so the data rate that `SentKbps`
  // computes stays clean of them.
  path->total_sent_bytes += wire_bytes;
  path->total_probe_bytes += wire_bytes;
  if (path->probing && path->probe_first_sent.IsMinusInfinity()) {
    path->probe_first_sent = now;
  }
}

void PathController::RecordSent(PathRuntime* path,
                                size_t /*wire_bytes*/,
                                Timestamp now) {
  const uint64_t data_sent = path->total_sent_bytes - path->total_probe_bytes;
  if (!path->sent_bytes.empty() &&
      path->sent_bytes.back().first == now.ms()) {
    path->sent_bytes.back().second = data_sent;
  } else {
    path->sent_bytes.emplace_back(now.ms(), data_sent);
  }
  while (!path->sent_bytes.empty() &&
         now.ms() - path->sent_bytes.front().first > kSendHistory.ms()) {
    path->sent_bytes.pop_front();
  }
}

void PathController::OnSchedulerCounters(uint64_t media_bytes,
                                         uint64_t parity_bytes,
                                         uint64_t rtx_bytes,
                                         uint64_t padding_bytes,
                                         Timestamp now) {
  counter_history_.push_back(
      {now.ms(), media_bytes, parity_bytes, rtx_bytes, padding_bytes});
  // Keep the front of the deque the most recent sample a full window back:
  // every sample older than that is dropped, one per call, so the deque
  // stays two or three samples long.
  while (counter_history_.size() > 1 &&
         now.ms() - counter_history_[1].time_ms >= kCounterWindowMs) {
    counter_history_.pop_front();
  }
  const CounterSample& base = counter_history_.front();
  const int64_t span_ms = now.ms() - base.time_ms;
  // Two control ticks can land on the same millisecond (a task that fell
  // behind is requeued with zero delay): the span is then zero and no rate
  // can be read out of it. The rates of the previous window stand until a
  // real span exists again.
  if (span_ms < kCounterMinSpanMs) {
    return;
  }
  auto rate = [span_ms](uint64_t now_bytes, uint64_t base_bytes) {
    // The counters are monotonic except across a session restart; the int64
    // difference keeps a wrap negative instead of astronomic.
    const int64_t delta = static_cast<int64_t>(now_bytes) -
                          static_cast<int64_t>(base_bytes);
    return static_cast<int>(std::max<int64_t>(0, delta) * 8 / span_ms);
  };
  media_kbps_ = rate(media_bytes, base.media_bytes);
  parity_kbps_ = rate(parity_bytes, base.parity_bytes);
  rtx_kbps_ = rate(rtx_bytes, base.rtx_bytes);
  padding_kbps_ = rate(padding_bytes, base.padding_bytes);
}

double PathController::ReceivedBytesAt(const PathRuntime& path,
                                       int64_t time_ms,
                                       bool probe) const {
  auto value_of = [probe](const ReportSnapshot& report) {
    return probe ? report.probe_bytes : report.received_bytes;
  };
  if (path.reports.empty()) {
    return 0;
  }
  if (time_ms >= path.reports.back().time_ms) {
    return static_cast<double>(value_of(path.reports.back()));
  }
  if (time_ms <= path.reports.front().time_ms) {
    // Before the first report nothing had been acknowledged yet.
    return 0;
  }
  for (size_t i = 1; i < path.reports.size(); ++i) {
    const ReportSnapshot& next = path.reports[i];
    if (time_ms <= next.time_ms) {
      const ReportSnapshot& prev = path.reports[i - 1];
      const double span = std::max<int64_t>(1, next.time_ms - prev.time_ms);
      const double t = (time_ms - prev.time_ms) / span;
      return static_cast<double>(value_of(prev)) +
             t * static_cast<double>(value_of(next) - value_of(prev));
    }
  }
  return static_cast<double>(value_of(path.reports.back()));
}

std::pair<double, double> PathController::ReportCountersAt(
    const PathRuntime& path,
    int64_t time_ms) const {
  if (path.reports.empty()) {
    return {0, 0};
  }
  if (time_ms >= path.reports.back().time_ms) {
    return {path.reports.back().expected, path.reports.back().received};
  }
  if (time_ms <= path.reports.front().time_ms) {
    return {0, 0};
  }
  for (size_t i = 1; i < path.reports.size(); ++i) {
    const ReportSnapshot& next = path.reports[i];
    if (time_ms <= next.time_ms) {
      const ReportSnapshot& prev = path.reports[i - 1];
      const double span = std::max<int64_t>(1, next.time_ms - prev.time_ms);
      const double t = (time_ms - prev.time_ms) / span;
      return {prev.expected + t * (next.expected - prev.expected),
              prev.received + t * (next.received - prev.received)};
    }
  }
  return {path.reports.back().expected, path.reports.back().received};
}

int PathController::AckedKbps(const PathRuntime& path,
                              int window_ms,
                              Timestamp now) const {
  const double bytes =
      ReceivedBytesAt(path, now.ms()) - ReceivedBytesAt(path, now.ms() - window_ms);
  return static_cast<int>(std::max(0.0, bytes) * 8 / window_ms);
}

int PathController::LatestAckedKbps(const PathRuntime& path,
                                    int window_ms) const {
  if (path.reports.empty()) {
    return 0;
  }
  const int64_t end_ms = path.reports.back().time_ms;
  const double bytes =
      ReceivedBytesAt(path, end_ms) - ReceivedBytesAt(path, end_ms - window_ms);
  return static_cast<int>(std::max(0.0, bytes) * 8 / window_ms);
}

int PathController::PeakDeliveredKbps(const PathRuntime& path,
                                      int window_ms, int64_t from_ms,
                                      int64_t to_ms) const {
  if (path.reports.empty() || window_ms <= 0) {
    return 0;
  }
  // Loss compensation uses the path's own random floor: a link that loses
  // 20% for reasons of its own delivers 80% of what it carries, and the
  // floor is the part of the loss that is not congestion.
  const double loss_compensation =
      1.0 / (1.0 - std::clamp(path.random_loss_floor, 0.0, 0.5));
  int peak = 0;
  int64_t previous_time = -1;
  for (const ReportSnapshot& report : path.reports) {
    const bool in_window =
        report.time_ms >= from_ms && report.time_ms <= to_ms;
    // A window ending at this report interpolates between it and the
    // report before it. A gap under twice the window interpolates
    // honestly; one over it does not - the linear read between two
    // samples a queue apart turns a stalled report stream into a
    // delivery of megabits. Skip the windows a gap poisons.
    const bool poisoned =
        previous_time >= 0 && report.time_ms - previous_time > 2 * window_ms;
    previous_time = report.time_ms;
    if (!in_window || poisoned) {
      continue;
    }
    const double bytes = ReceivedBytesAt(path, report.time_ms) -
                         ReceivedBytesAt(path, report.time_ms - window_ms);
    const int kbps = static_cast<int>(std::max(0.0, bytes) * 8 / window_ms *
                                      loss_compensation);
    peak = std::max(peak, kbps);
  }
  return peak;
}

int PathController::SentKbps(const PathRuntime& path,
                             int window_ms,
                             Timestamp now) const {
  return SentKbpsAt(path, window_ms, now.ms());
}

int PathController::SentKbpsAt(const PathRuntime& path,
                               int window_ms,
                               int64_t end_ms) const {
  if (path.sent_bytes.empty()) {
    return 0;
  }
  const int64_t since_ms = end_ms - window_ms;
  // The cumulative counters at the two window edges: the deque holds
  // (time, cumulative data bytes) samples, so the value at an edge is the
  // newest sample at or before it. An edge before the first sample has no
  // reading - the rate is unknown, not zero.
  uint64_t before = 0;
  uint64_t at_end = 0;
  bool have_end = false;
  for (const auto& sample : path.sent_bytes) {
    if (sample.first <= since_ms) {
      before = sample.second;
    }
    if (sample.first <= end_ms) {
      at_end = sample.second;
      have_end = true;
    } else {
      break;
    }
  }
  if (!have_end) {
    return 0;
  }
  return static_cast<int>(
      std::max<double>(0, static_cast<double>(at_end - before)) * 8 /
      window_ms);
}

void PathController::UpdateLoss(PathRuntime& path, Timestamp now) {
  if (path.reports.empty()) {
    return;
  }
  // The window ends at the newest report: while a shared queue holds the
  // reports back, a window ending at `now` measures nothing at all.
  const int64_t end_ms = path.reports.back().time_ms;
  const auto [expected0, received0] =
      ReportCountersAt(path, end_ms - config_.loss_window_ms);
  const auto [expected1, received1] = ReportCountersAt(path, end_ms);
  const double expected = expected1 - expected0;
  if (expected < kMinLossSamples) {
    return;
  }
  path.loss_ratio =
      std::clamp((expected - (received1 - received0)) / expected, 0.0, 1.0);
  // The stability check is fed the filtered loss, refreshed once a second:
  // a single measurement window at the acceptance loss rate is far too
  // noisy to evict on, which is the same reason the simulated pipeline
  // feeds its per second smoothing to the same rule.
  if (now.ms() >= path.next_loss_ema_ms) {
    path.next_loss_ema_ms = now.ms() + 1000;
    path.loss_ema = path.loss_ema < 0
                        ? path.loss_ratio
                        : 0.7 * path.loss_ema + 0.3 * path.loss_ratio;
    ++path.loss_ema_updates;
  }
  path.loss_history.emplace_back(now.ms(), path.loss_ratio);
  while (!path.loss_history.empty() &&
         now.ms() - path.loss_history.front().first > kLossFloorWindow.ms()) {
    path.loss_history.pop_front();
  }
  path.random_loss_floor = 1.0;
  for (const auto& sample : path.loss_history) {
    path.random_loss_floor = std::min(path.random_loss_floor, sample.second);
  }
}

bool PathController::IsLoadVerdict(const std::string& reason) {
  return reason == "sustained overload below 2 Mbps" ||
         reason == "bandwidth left 2-10 Mbps";
}

void PathController::Evict(PathRuntime& path,
                           const std::string& reason,
                           Timestamp now) {
  if (!path.active && path.phase != PathPhase::kActive) {
    return;
  }
  // A load verdict on the last live path says "this path cannot carry
  // what was asked", not "the path is gone": throwing it out would take
  // the whole set dark with nothing to fall back on, and the paths that
  // might return (see the fast readmission below) are all evicted too.
  // It is demoted instead: the estimate goes to the floor, the hold
  // keeps the growth probes quiet, and the eviction ledger is cleared so
  // the same verdict cannot accumulate into a real eviction.
  if (IsLoadVerdict(reason) && path.feedback_alive && active_count_ <= 1) {
    path.capacity_kbps = BackoffFloorKbps();
    path.known_capacity_kbps = path.capacity_kbps;
    path.hold_until =
        MsAfter(now, config_.backoff_hold_rtt_multiples * RttMs(path) +
                         config_.backoff_hold_extra_ms);
    path.overuse_times.clear();
    path.below_band_ticks = 0;
    path.unstable_ticks = 0;
    ++estimate_counters_.demotions;
    RTC_LOG(LS_VERBOSE) << "EST " << path.id << " demoted (" << reason
                        << ") cap->" << path.capacity_kbps;
    return;
  }
  path.active = false;
  path.phase = PathPhase::kEvicted;
  path.cooldown_until = MsAfter(now, config_.evicted_cooldown_ms);
  path.active_since = Timestamp::MinusInfinity();
  path.last_evict_reason = reason;
  path.soft_eviction = IsLoadVerdict(reason);
  path.evicted_at = now;
  ++path.evictions;
  if (reason.rfind("loss diverged") == 0) {
    ++path.evictions_for_loss;
  }
  path.hold_until = Timestamp::MinusInfinity();
}

void PathController::FastTick(Timestamp now) {
  MaintainHandshakes(now);
  MaintainProbes(now);
}

void PathController::Tick(Timestamp now) {
  FastTick(now);
  UpdateMeasurements(now);
  RunRateControl(now);
  UpdateBottlenecks(now);
  MaintainGroupProbe(now);
  RunSelection(now);
  UpdateAggregate(now);
}

void PathController::MaintainHandshakes(Timestamp now) {
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    if (path.phase == PathPhase::kRetired) {
      // A retired path does not talk: its lease is gone, so neither the
      // handshake retries nor the recovery of an eviction apply to it.
      continue;
    }
    if (path.phase == PathPhase::kHandshaking) {
      if (path.hs_step >= config_.handshake_round_trips) {
        // The handshake itself is done; this path waits for a connect
        // probe slot, which `MaintainProbes` hands out.
        continue;
      }
      if (now >= path.hs_next_send) {
        if (now - path.hs_started > Ms(HandshakeTimeoutMs(path))) {
          path.phase = PathPhase::kFailed;
          path.retry_at = MsAfter(now, config_.failed_retry_ms);
        } else {
          StartHandshakeStep(path, now);
        }
      }
    } else if (path.phase == PathPhase::kFailed && started_ &&
               now >= path.retry_at) {
      path.phase = PathPhase::kHandshaking;
      path.hs_step = 0;
      path.hs_started = now;
      path.capacity_kbps = 0;
      path.probe_deferred = false;
      path.reports.clear();
      StartHandshakeStep(path, now);
    } else if (path.phase == PathPhase::kEvicted && started_ &&
               path.soft_eviction && path.feedback_alive &&
               now - path.evicted_at >= Ms(config_.starved_cooldown_ms) &&
               static_cast<int>(active_count_) <
                   std::max(1, wanted_path_count_ / 2)) {
      // A soft-evicted path comes back without a handshake or a connect
      // probe once the set has run thin for the starved cooldown: its
      // lease and its last measured capacity are still the best knowledge
      // there is, and a cascade of load verdicts must not black the
      // session out for the full cooldown plus a handshake plus a probe.
      // It returns at that capacity, held for one backoff so the verdict
      // that threw it out gets the time to clear.
      path.phase = PathPhase::kReady;
      path.cooldown_until = Timestamp::MinusInfinity();
      path.capacity_kbps = std::clamp(
          path.known_capacity_kbps, BackoffFloorKbps(),
          config_.path_rate_ceiling_kbps);
      path.known_capacity_kbps = path.capacity_kbps;
      path.hold_until =
          MsAfter(now, config_.backoff_hold_rtt_multiples *
                           std::max(1, RttMs(path)) +
                       config_.backoff_hold_extra_ms);
      path.below_band_ticks = 0;
      path.unstable_ticks = 0;
      path.overuse_times.clear();
      path.evicted_at = Timestamp::MinusInfinity();
      path.soft_eviction = false;
      ++estimate_counters_.readmissions;
      RTC_LOG(LS_VERBOSE) << "EST " << path.id << " readmitted cap->"
                          << path.capacity_kbps;
    } else if (path.phase == PathPhase::kEvicted && started_ &&
               now >= path.cooldown_until) {
      // An eviction was a verdict about the load the path carried, not
      // about the path itself, and its cause can be gone. Without a way
      // back, one eviction wave would end the session for good, so the
      // path is measured again from scratch once its cooldown is over.
      path.phase = PathPhase::kHandshaking;
      path.hs_step = 0;
      path.hs_started = now;
      path.probe_deferred = false;
      path.capacity_kbps = 0;
      path.known_capacity_kbps = 0;
      path.rate_kbps = 0;
      path.below_band_ticks = 0;
      path.unstable_ticks = 0;
      path.overuse_times.clear();
      path.soft_eviction = false;
      path.evicted_at = Timestamp::MinusInfinity();
      path.hold_until = Timestamp::MinusInfinity();
      StartHandshakeStep(path, now);
    }
  }
}

void PathController::MaintainProbes(Timestamp now) {
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    if (!path.probing) {
      continue;
    }
    if (!path.feedback_alive &&
        now - path.probe_step_start > kFeedbackDeadForRetry &&
        path.connect_probe) {
      // Nothing comes back: the probe can never be evaluated.
      path.probing = false;
      path.phase = PathPhase::kFailed;
      path.retry_at = MsAfter(now, config_.failed_retry_ms);
      continue;
    }
    if (now >= path.probe_step_eval) {
      EvaluateProbeStep(path, now);
    }
  }
  // Handshakes that finished while every connect probe slot was taken.
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    if (path.phase == PathPhase::kHandshaking && path.probe_deferred &&
        now >= path.next_probe_time) {
      if (RunningConnectProbes() >= config_.max_connect_probes) {
        path.next_probe_time = MsAfter(now, 10);
        continue;
      }
      path.probe_deferred = false;
      BeginProbe(path, now);
    }
  }
  // A ready path whose estimate sank below the band is measured again
  // after a while instead of being written off for the whole session. The
  // common cause is that the rest of the set was using the link while this
  // path measured, so the next attempt waits for a free probe slot and a
  // shallow queue instead of adding to the load that displaced it.
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    if (path.phase == PathPhase::kReady && !path.probing &&
        path.below_band_ticks >= kBelowBandTicks &&
        now >= path.next_probe_time) {
      const bool busy = RunningConnectProbes() >= config_.max_connect_probes ||
                        RunningGrowthProbes() > 0 ||
                        now < next_growth_probe_not_before_;
      if (busy || path.queue_delay_ms > kGrowthProbeQueueDelayMs) {
        path.next_probe_time = MsAfter(now, 10);
        continue;
      }
      path.next_probe_time = MsAfter(now, config_.probe_cooldown_ms * 4);
      BeginProbe(path, now);
      BookGrowthProbeSlot(path, now);
    }
  }
}

void PathController::UpdateMeasurements(Timestamp now) {
  // The whole set silent at once is a different event from one path going
  // quiet: every path's feedback dying together is what a link blink, a
  // network hop dropping out or a shape change on the far side looks
  // like, and it usually ends within a second. While it lasts, the death
  // verdict waits out `feedback_lost_grace_ms` on top of the usual one -
  // the paths keep their phases, capacities and group caps, and the
  // revival is a ping echo and a control pass, not an eviction plus a
  // fresh handshake. The set is read by phase, not by the active flags:
  // the selection drops a feedback-dead path on the same tick that
  // notices, and the flags would never describe a full set.
  bool set_silent = false;
  if (media_ready_) {
    bool any_set_path = false;
    set_silent = true;
    for (const auto& owned : paths_) {
      if (owned->phase == PathPhase::kActive ||
          owned->phase == PathPhase::kReady) {
        any_set_path = true;
        if (owned->feedback_alive) {
          set_silent = false;
          break;
        }
      }
    }
    set_silent = set_silent && any_set_path;
  }
  if (set_silent) {
    if (set_silent_since_.IsMinusInfinity()) {
      set_silent_since_ = now;
    }
  } else {
    set_silent_since_ = Timestamp::MinusInfinity();
  }
  const TimeDelta death_after =
      kFeedbackDeadForRetry +
      (set_silent ? Ms(config_.feedback_lost_grace_ms) : TimeDelta::Zero());
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    if (path.phase == PathPhase::kRetired) {
      // A retired path keeps its counters for the usage report but is no
      // evidence about anything: it must not flip into `kFailed` (which
      // would restart its handshake) and it must not be evicted.
      path.acked_kbps = 0;
      path.sent_kbps = 0;
      continue;
    }
    path.feedback_alive =
        path.last_feedback.IsFinite() &&
        now - path.last_feedback <= Ms(config_.feedback_timeout_ms);
    if (path.phase != PathPhase::kActive && path.phase != PathPhase::kReady) {
      path.acked_kbps = 0;
      path.sent_kbps = 0;
      continue;
    }
    path.acked_kbps = AckedKbps(path, kAckedMidMs, now);
    path.sent_kbps = SentKbps(path, kSentWindowMs, now);
    UpdateLoss(path, now);
    if (!path.feedback_alive) {
      // Wait before declaring a path dead so that one lost report (20% of
      // them are at the acceptance loss rate) does not count as an outage.
      // A set-wide silence waits longer (see `death_after` above).
      if (path.feedback_lost_at.IsMinusInfinity()) {
        path.feedback_lost_at = now;
      } else if (now - path.feedback_lost_at > death_after) {
        // The death itself is the verdict: record it as the eviction the
        // usage contract reports (kUnreachable), even though selection has
        // usually taken the path out of the active set long before this
        // timeout - `Evict` only marks a path that still carries media.
        path.last_evict_reason = "feedback lost";
        ++path.evictions;
        Evict(path, "feedback lost", now);
        path.phase = PathPhase::kFailed;
        path.retry_at = MsAfter(now, config_.failed_retry_ms);
        path.feedback_lost_at = Timestamp::MinusInfinity();
        path.probing = false;
      }
    } else {
      path.feedback_lost_at = Timestamp::MinusInfinity();
    }
  }
}

void PathController::RunRateControl(Timestamp now) {
  overusing_now_.clear();
  congested_now_.clear();
  const bool want_more = quality_.bandwidth_limited();
  // A growth probe may start while the set runs fewer than
  // `max_growth_probes` of them, the last one had the time to come back and
  // be judged, and no connect probe is measuring. Paths of one bottleneck
  // group still take turns (checked per candidate below): two probes on
  // paths that overload together would measure each other's bursts, and
  // probes that never get a free run add up to a second stream of padding
  // that the link carries instead of video - which eats the very room the
  // next probe is looking for.
  bool growth_probe_free =
      RunningConnectProbes() == 0 &&
      RunningGrowthProbes() < config_.max_growth_probes &&
      now >= next_growth_probe_not_before_;
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    if (path.phase != PathPhase::kActive && path.phase != PathPhase::kReady) {
      continue;
    }
    const int rtt_ms = RttMs(path);
    const int root =
        GroupRoot(group_parent_, static_cast<int>(IndexOf(path)));
    const bool delay_overuse =
        path.trend->State() == BandwidthUsage::kBwOverusing;
    const double excess_loss = path.loss_ratio - path.random_loss_floor;
    // A probe that just ended leaves its own queue draining behind it, and
    // the delay trend of that drain is about the probe, not about the
    // link: the detector starts fresh after the probe, so a few echoes
    // through the draining queue are enough to flag it. The depth of the
    // queue and the loss above the path's own floor are read as they are -
    // they are evidence about the link even right after a probe.
    const bool post_probe_drain =
        !path.probing && now < path.probe_step_eval + Ms(rtt_ms);
    // A running group probe flags its own members the same way: the step
    // queues on the shared link, the echoes come back through that queue
    // for a round trip and a tail, and every delay signal in the window
    // is the probe talking about itself. Trend, absolute depth - both.
    // Loss is not exempt: a step that actually overflowed the link into
    // dropping is evidence about the link.
    const bool group_burst =
        path.phase == PathPhase::kActive &&
        root == group_burst_root_ && now < group_burst_until_;
    // Random loss alone never throttles a path. Loss above its own floor
    // while its delay is inflated is a queue overflowing. A queue that is
    // already far deeper than it ever idle-stood is treated the same way:
    // it is filling, and waiting for the drops or for the delay detector
    // would let it grow to the queue limit first.
    const bool delay_evidence =
        (delay_overuse && !post_probe_drain) ||
        path.queue_delay_ms > kCongestedQueueDelayMs;
    const bool loss_evidence =
        excess_loss > config_.excess_loss_backoff && path.queue_delay_ms > 5;
    const bool congested =
        path.phase == PathPhase::kActive && !path.probing &&
        (loss_evidence || (delay_evidence && !group_burst));
    if (group_burst && delay_evidence && !loss_evidence) {
      ++estimate_counters_.probe_burst_exemptions;
    }
    if (congested) {
      congested_now_.push_back(IndexOf(path));
    }
    if (path.probing) {
      continue;
    }
    if (path.phase == PathPhase::kReady) {
      // Not in use right now. When more bandwidth would help, look for it
      // so that a spare path is measured when it is needed - but not while
      // the path is congested, where the probe would only pile onto the
      // queue that is already overflowing.
      const bool capped = group_cap_kbps_.count(root) > 0;
      // A quota bound path is not asked for spare capacity: the step is
      // sized from the capacity estimate, so it would probe past the
      // quota the lease set.
      if (want_more && !capped && !QuotaBound(path) &&
          path.capacity_kbps > 0 &&
          path.capacity_kbps < config_.path_rate_ceiling_kbps &&
          now >= path.next_probe_time && !congested && growth_probe_free &&
          !GrowthFlightInGroup(root) &&
          path.queue_delay_ms <= kGrowthProbeQueueDelayMs) {
        StartCapacityProbe(path, now);
        BookGrowthProbeSlot(path, now);
        growth_probe_free =
            RunningGrowthProbes() < config_.max_growth_probes;
      }
      continue;
    }

    if (now < path.hold_until) {
      continue;
    }
    if (congested) {
      // How hard the evidence is. A path that used its credit - the media
      // actually filled the rate it was given - is pushing a real queue,
      // and a path losing above its own floor is dropping real packets:
      // both cut to what they delivered, as before. Every other backoff
      // is soft: the flag may be another member's probe burst echoing
      // through the shared queue, or a demand-limited path's own echo.
      // It still holds and it still re-prices by 0.85, but it does not
      // read its own delivery as the link and it does not earn an
      // eviction credit.
      const bool uses_credit =
          path.rate_kbps > 0 &&
          path.sent_kbps >= 0.85 * path.rate_kbps;
      const bool hard = uses_credit || loss_evidence;
      const char* cause = hard ? "backoff" : "soft-backoff";
      int target = 0;
      if (hard) {
        const int acked_short = LatestAckedKbps(path, kAckedShortMs);
        // Loss compensation is priced with the path's own random floor,
        // not with the measured loss: a queue overflowing on a shared
        // link is what the backoff is reacting to, and compensating for
        // it would read the congestion as capacity.
        const double loss_compensation =
            1.0 / (1.0 - std::clamp(path.random_loss_floor, 0.0, 0.5));
        target = static_cast<int>(config_.backoff_factor * acked_short *
                                  loss_compensation);
      } else {
        target = static_cast<int>(config_.backoff_factor *
                                  path.capacity_kbps);
      }
      // A backoff never writes the estimate out of the usable band. Paths
      // that share a link with the rest of the set are all backed off at
      // once, and with every estimate below the band the whole set would
      // evict itself. Their rate is capped by the shared bottleneck group
      // instead, which is what keeps the link from overloading.
      const int before_backoff = path.capacity_kbps;
      path.capacity_kbps = std::clamp(
          std::min(path.capacity_kbps, target), BackoffFloorKbps(),
          config_.path_rate_ceiling_kbps);
      TraceEstimate(path.id, cause, before_backoff, path.capacity_kbps, now, path.queue_delay_ms, path.loss_ratio);
      if (hard) {
        ++estimate_counters_.backoffs_hard;
      } else {
        ++estimate_counters_.backoffs_soft;
      }
      path.known_capacity_kbps = path.capacity_kbps;
      path.hold_until = MsAfter(now, config_.backoff_hold_rtt_multiples * rtt_ms +
                                          config_.backoff_hold_extra_ms);
      if (hard) {
        ++path.overuse_events;
        path.overuse_times.push_back(now);
      }
      path.next_probe_time = MsAfter(now, kProbeRetryDelay.ms());
      overusing_now_.push_back(IndexOf(path));
      while (!path.overuse_times.empty() &&
             now - path.overuse_times.front() >
                 Ms(config_.sustained_overuse_ms)) {
        path.overuse_times.pop_front();
      }
      if (static_cast<int>(path.overuse_times.size()) >= kSustainedOveruses &&
          path.capacity_kbps <= BackoffFloorKbps()) {
        Evict(path, "sustained overload below 2 Mbps", now);
      }
      continue;
    }

    if (path.capacity_kbps >= config_.path_rate_ceiling_kbps) {
      continue;
    }
    // Media that fills the path lets the estimate creep up, one growth step
    // per round trip, until the delay detector says stop. A congested path
    // is not growing: its link is full, and the bytes it delivers are the
    // link, not headroom.
    const bool saturated =
        !congested && path.rate_kbps > 0 &&
        path.sent_kbps >= 0.85 * path.rate_kbps;
    if (saturated) {
      const double per_rtt = 1.0 + config_.ambient_growth_percent / 100.0;
      const double step =
          1.0 + (per_rtt - 1.0) *
                    std::min(1.0, control_interval_ms_ /
                                    static_cast<double>(std::max(control_interval_ms_, rtt_ms)));
      const int grown = std::min(
          config_.path_rate_ceiling_kbps,
          static_cast<int>(path.capacity_kbps * step + 0.5));
      if (grown > path.capacity_kbps) {
        // One line per path every 400 ms: the ambient growth writes every
        // control tick while the path is saturated.
        if (path.last_ambient_trace.IsMinusInfinity() ||
            now - path.last_ambient_trace >= TimeDelta::Millis(400)) {
          path.last_ambient_trace = now;
          TraceEstimate(path.id, "ambient", path.capacity_kbps, grown, now,
                        path.queue_delay_ms, path.loss_ratio);
        }
        path.capacity_kbps = grown;
      }
    }
    // Idle capacity is only found by asking: send a short probe above the
    // estimate and keep it if the path delivered it. Not while congested -
    // the probe would land on the queue that is already overflowing - and
    // not while the quota binds, where the step would ask for capacity
    // the lease does not pay for.
    const bool capped = group_cap_kbps_.count(root) > 0;
    if (want_more && !capped && !QuotaBound(path) &&
        now >= path.next_probe_time && !congested &&
        growth_probe_free && !GrowthFlightInGroup(root) &&
        path.queue_delay_ms <= kGrowthProbeQueueDelayMs) {
      StartCapacityProbe(path, now);
      BookGrowthProbeSlot(path, now);
      growth_probe_free =
          RunningGrowthProbes() < config_.max_growth_probes;
    }
  }
}

void PathController::StartCapacityProbe(PathRuntime& path, Timestamp now) {
  // A per path step can only speak for a path that is not known to share
  // a link: one path of a group cannot push far enough to test a link
  // that the whole set is using, and its own link saturates first. Growth
  // of a group cap is probed as a group, in `MaintainGroupProbe`.
  path.probe_steps = {{std::min(config_.path_rate_ceiling_kbps,
                                path.capacity_kbps *
                                    config_.probe_growth_percent / 100),
                       config_.probe_duration_ms}};
  path.probe_step = 0;
  path.connect_probe = false;
  path.probe_capacity_before_kbps = path.capacity_kbps;
  path.probing = true;
  StartProbeStep(path, now);
}

void PathController::DissolveGroup(int root, int64_t justified_kbps,
                                   Timestamp now) {
  ++estimate_counters_.dissolves;
  RTC_LOG(LS_VERBOSE) << "EST group " << root << " dissolve justified="
                      << justified_kbps;
  int members = 0;
  for (const auto& owned : paths_) {
    const size_t index = IndexOf(*owned);
    if (owned->active &&
        GroupRoot(group_parent_, static_cast<int>(index)) == root) {
      ++members;
    }
  }
  const int share = static_cast<int>(
      std::max<int64_t>(BackoffFloorKbps(),
                        justified_kbps / std::max(1, members)));
  for (const auto& owned : paths_) {
    const size_t index = IndexOf(*owned);
    if (owned->active &&
        GroupRoot(group_parent_, static_cast<int>(index)) == root) {
      group_parent_[index] = static_cast<int>(index);
      owned->capacity_kbps = std::clamp(
          std::min(owned->capacity_kbps, share), BackoffFloorKbps(),
          config_.path_rate_ceiling_kbps);
      owned->known_capacity_kbps = owned->capacity_kbps;
    }
  }
  group_cap_kbps_.erase(root);
  group_last_shared_overload_.erase(root);
  group_probe_failures_.erase(root);
}

void PathController::MaintainGroupProbe(Timestamp now) {
  if (group_probe_.has_value()) {
    if (now < group_probe_->eval_at) {
      return;
    }
    EvaluateGroupProbe(now);
    return;
  }
  if (now < next_group_probe_not_before_) {
    return;
  }
  StartGroupProbe(now);
}

void PathController::StartGroupProbe(Timestamp now) {
  // The biggest known group with room to be wrong about: its members carry
  // media, its cap is what the quality decision is reading, and no member
  // is congested right now.
  std::map<int, int> group_sizes;
  // The groups' quota sums, accumulated before the queue delay check so
  // no active member is missed, and whether any member carries no quota
  // at all (0 = unlimited): one unlimited member leaves the group
  // unbounded.
  std::map<int, int64_t> group_quota_sum;
  std::set<int> unlimited_groups;
  std::set<int> congested_groups;
  for (const auto& owned : paths_) {
    if (owned->phase != PathPhase::kActive || owned->probing) {
      continue;
    }
    const int root = GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned)));
    // The quota binds a group only when the cap already sits at what
    // every member is paid for together. One member at its own ceiling
    // clamps its share (`EffectiveRateKbps`) and nothing else: gating
    // the probe on a single quota-bound member turned a leased
    // session's estimate into a ratchet that could only fall - the cap
    // reset sat just above what the demand limited members carried, and
    // the probe that would have justified more never ran again.
    if (owned->quota_kbps > 0) {
      group_quota_sum[root] += owned->quota_kbps;
    } else {
      unlimited_groups.insert(root);
    }
    if (owned->queue_delay_ms > kGrowthProbeQueueDelayMs) {
      // One member with a full queue is enough: the group's delivery over
      // the step would then include that queue draining, which reads as
      // room that is not there.
      congested_groups.insert(root);
      continue;
    }
    ++group_sizes[root];
  }
  int root = -1;
  int members = 0;
  for (const auto& [candidate_root, size] : group_sizes) {
    if (group_cap_kbps_.count(candidate_root) == 0 ||
        congested_groups.count(candidate_root) > 0) {
      continue;
    }
    if (unlimited_groups.count(candidate_root) == 0) {
      const auto quota = group_quota_sum.find(candidate_root);
      const auto cap = group_cap_kbps_.find(candidate_root);
      if (quota != group_quota_sum.end() && quota->second > 0 &&
          cap != group_cap_kbps_.end() && cap->second >= quota->second) {
        // The cap already uses the group's whole quota: a step past it
        // would push the shared link past what the lease pays for.
        continue;
      }
    }
    if (size > members) {
      root = candidate_root;
      members = size;
    }
  }
  auto cap = group_cap_kbps_.find(root);
  if (root < 0 || cap == group_cap_kbps_.end()) {
    // Nothing to ask: without a known shared link the per path estimates
    // are the aggregate, and their probes do the asking.
    next_group_probe_not_before_ = MsAfter(now, config_.probe_cooldown_ms);
    return;
  }
  // Whether the members are pushing against the cap. Read before the
  // ceiling gate: a demand limited group parked at the safety ceiling is
  // exactly the state a link change leaves behind - the cap is at a bound
  // nobody tested and the media cannot unstick it - and it is the one
  // state that has to keep asking.
  bool demand_limited = false;
  {
    int64_t pushed_now = 0;
    for (const auto& owned : paths_) {
      if (owned->phase == PathPhase::kActive &&
          GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned))) ==
              root) {
        pushed_now += owned->sent_kbps;
      }
    }
    demand_limited =
        pushed_now < static_cast<int64_t>(0.90 * static_cast<double>(cap->second));
    if (demand_limited) {
      ++estimate_counters_.demand_cap_waits;
    }
  }
  // The cap the group may ask past: its lease's quota sum, when it has
  // one. A cap that already sits there is not wrong about the link -
  // the lease is the limit - and re-asking every cooldown only pushed
  // padding nobody was allowed to carry. Re-check after a recheck
  // period instead (the lease, the set or the demand may have moved).
  // The safety ceiling (`kMaxGroupCapKbps`) is different: it is a bound
  // on the ask, not evidence about the link, and a demand limited group
  // sitting at it keeps asking (throttled to the recheck period) - the
  // media cannot shrink the cap on its own, and only a step the link
  // refuses can.
  int64_t ceiling = kMaxGroupCapKbps;
  const auto quota_sum = group_quota_sum.find(root);
  const bool quota_ceiling =
      unlimited_groups.count(root) == 0 && quota_sum != group_quota_sum.end() &&
      quota_sum->second > 0;
  if (quota_ceiling) {
    ceiling = std::min(ceiling, quota_sum->second);
  }
  if (cap->second >= ceiling && (quota_ceiling || !demand_limited)) {
    next_group_probe_not_before_ = MsAfter(now, config_.ceiling_recheck_ms);
    RTC_LOG(LS_VERBOSE) << "GPROBE root " << root
                        << " unissued at_ceiling cap=" << cap->second
                        << " ceiling=" << ceiling;
    return;
  }
  // A cap the members do not push against is re-asked slowly: the room
  // is real but unused, and a step per cooldown is a burst at the raised
  // rate sixteen times a second on the link the steps ride on.
  if (demand_limited) {
    next_group_probe_not_before_ =
        MsAfter(now, config_.demand_cap_recheck_ms);
  }
  GroupProbe probe;
  probe.root = root;
  probe.start = now;
  probe.cap_before_kbps = cap->second;
  // The step: the group carries `step` more for `probe_duration_ms`, and
  // the verdict waits for the reports of the whole step, one round trip
  // and the depth of the queue behind it. The step also arrives spread
  // over its own serialization at the far end, so the verdict waits an
  // extra step for it, the same way the per path probes do; a verdict on
  // the head of the step alone would read the tail as a failed question.
  const int64_t duration_ms = config_.probe_duration_ms;
  const int64_t eval_extra = duration_ms + RttMsOfGroup(root) +
                             RttMsOfGroup(root) / 2 + config_.probe_settle_ms;
  for (const auto& owned : paths_) {
    if (owned->phase == PathPhase::kActive &&
        GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned))) == root) {
      // Every byte the group pushes counts here, padding included: the
      // padding is the part of the step the encoder does not fill, and it
      // is exactly the part that tests the link.
      probe.sent_before[IndexOf(*owned)] = owned->total_sent_bytes;
      probe.probe_before[IndexOf(*owned)] = owned->total_probe_bytes;
    }
  }
  int64_t max_queue_delay = 0;
  for (const auto& owned : paths_) {
    if (owned->phase == PathPhase::kActive &&
        GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned))) == root) {
      max_queue_delay = std::max<int64_t>(max_queue_delay, owned->queue_delay_ms);
      const double loss_compensation =
          1.0 / (1.0 - std::clamp(owned->random_loss_floor, 0.0, 0.5));
      probe.delivered_kbps_before += static_cast<int64_t>(
          LatestAckedKbps(*owned, kAckedMidMs) * loss_compensation);
    }
  }
  probe.queue_delay_before_ms = static_cast<int>(max_queue_delay);

  probe.eval_at =
      MsAfter(now, duration_ms + eval_extra + max_queue_delay);
  // The step is a fraction of what the group is delivering, never of what
  // the cap claims: a probe that rides on its own padding would keep
  // answering itself and climb the cap to the ceiling. It is also clamped
  // to the ceiling above: the last step of a lease-capped group must not
  // push past the quota to get there.
  int64_t step = std::max<int64_t>(
      1000, static_cast<int64_t>(probe.delivered_kbps_before *
                                 config_.group_probe_step_percent / 100));
  step = std::min(step, ceiling - static_cast<int64_t>(cap->second));
  cap->second = static_cast<int>(
      std::min<int64_t>(static_cast<int64_t>(cap->second) + step,
                        kMaxGroupCapKbps));
  // The padding the step asks for: what the step wants to see the link
  // carry beyond the media that is flowing anyway, over the step's
  // duration. The ask is the raised cap bounded by roughly twice the
  // delivery plus a floor - enough above the push to test the room the
  // cap claims, but no longer the (cap - delivery) fill that pushed
  // several hundred kilobytes into a link a fraction that size in one
  // step. A link the ask fits answers "carried"; a link it does not fit
  // queues and the verdict reads what got through instead. This is what
  // the verdict's conclusiveness is judged on - media has priority over
  // padding in the scheduler, so a demand limited group emits only the
  // share of this its media left over.
  int64_t ask_kbps = std::min<int64_t>(
      cap->second, std::max<int64_t>(10000,
                                     2 * probe.delivered_kbps_before + 10000));
  // When the ladder is bandwidth limited the question is not "is there a
  // bit more room" but "does the link carry the rung the policy wants".
  // The ask is then that rung's own price - the usable the rung needs
  // plus the overhead the wire has to carry around it - instead of a
  // fraction of what the group happens to deliver. A fraction of the
  // delivery can only ever confirm the demand: the verdict reads the
  // push, the push is the demand, and the climb to the next rung crawls
  // one demand-sized step per probe. A link the rung's ask fits answers
  // carried in one step; a link it does not fit queues, and the refused
  // or failed verdict still writes what got through - one step, one
  // answer, whichever way.
  if (quality_.bandwidth_limited()) {
    const VideoResolution target = quality_.target().resolution;
    if (target != VideoResolution::k4k) {
      const auto next = static_cast<VideoResolution>(
          static_cast<int>(target) + 1);
      const int64_t rung_ask = static_cast<int64_t>(MinUsableKbpsFor(next)) +
                               PricedOverheadKbps();
      if (rung_ask > ask_kbps && rung_ask <= ceiling) {
        ask_kbps = rung_ask;
      }
    }
  }
  probe.padding_asked_bytes =
      std::max<int64_t>(0, ask_kbps - probe.delivered_kbps_before) *
      duration_ms / 8;
  probe.ask_kbps = ask_kbps;
  probe.demand_limited = demand_limited;
  group_probe_ = probe;
  // The probe's own members are exempt from their burst's delay evidence
  // until the echoes of the step have had the time to come back.
  group_burst_root_ = root;
  group_burst_until_ =
      MsAfter(now, duration_ms + RttMsOfGroup(root) +
                       config_.probe_burst_tail_ms);
}

void PathController::EvaluateGroupProbe(Timestamp now) {
  GroupProbe probe = *group_probe_;
  group_probe_.reset();
  // A step the link carried means there is more room: ask again at once.
  // A step it did not carry means the queue took it; give it time to
  // drain before the next question.
  next_group_probe_not_before_ = Timestamp::MinusInfinity();
  auto cap = group_cap_kbps_.find(probe.root);
  if (cap == group_cap_kbps_.end()) {
    return;
  }
  int64_t sent_rise = 0;
  double delivered_rise = 0;
  for (const auto& [index, sent_at_start] : probe.sent_before) {
    PathRuntime* member = paths_[index].get();
    if (member->phase != PathPhase::kActive ||
        GroupRoot(group_parent_, static_cast<int>(index)) != probe.root) {
      continue;
    }
    sent_rise += member->total_sent_bytes - sent_at_start;
    // Both ends of the delivery are read from the report history now, so
    // the measurement covers exactly the probe window no matter how far
    // the reports were behind when the step started.
    delivered_rise += ReceivedBytesAt(*member, probe.eval_at.ms()) -
                      ReceivedBytesAt(*member, probe.start.ms());
  }
  // The old verdict - the window's delivered share of what was pushed, a
  // share scaled by how much of the window could plausibly have made it
  // back - is gone. The verdict itself is the link's peak delivery
  // against the ask (below): a window where the media dominates the
  // bytes "carries" every step the media survives, and that verdict is
  // what let the climb rebuild a cap a refused write had just cut.
  // Conclusiveness first: the step only tests the link through its
  // padding, and the scheduler gives media priority over padding. On a
  // demand limited group - the media fills the paths the cap was going
  // to raise - most of the asked padding never goes out, and judging
  // that as a failure cut the cap to 1.1x the demand, every time. If
  // the group could not emit its conclusive share, there is no
  // verdict: restore the cap and ask again after the cooldown, however
  // the delivery reads.
  int64_t padding_sent = 0;
  for (const auto& [index, probe_at_start] : probe.probe_before) {
    PathRuntime* member = paths_[index].get();
    if (member->phase == PathPhase::kActive &&
        GroupRoot(group_parent_, static_cast<int>(index)) == probe.root) {
      padding_sent += static_cast<int64_t>(member->total_probe_bytes -
                                           probe_at_start);
    }
  }
  // What the step did to the members' queue. The bytes a deep queue
  // holds come back, so a carried verdict on them reads the buffer, not
  // the link: a step that parked the members' queue well past where it
  // started asked for more than the link can carry in real time, and
  // whatever it "delivered" is standing room, not capacity. The media
  // that shared the queue with the step paid for it in stale frames -
  // the walk stops where the queue starts.
  int64_t queue_delay_now = 0;
  for (const auto& [index, probe_at_start] : probe.probe_before) {
    PathRuntime* member = paths_[index].get();
    if (member->phase == PathPhase::kActive &&
        GroupRoot(group_parent_, static_cast<int>(index)) == probe.root) {
      queue_delay_now =
          std::max<int64_t>(queue_delay_now, member->queue_delay_ms);
    }
  }
  const bool conclusive =
      padding_sent >= static_cast<int64_t>(
          config_.probe_conclusive_share *
          static_cast<double>(probe.padding_asked_bytes));
  const bool queued = queue_delay_now - probe.queue_delay_before_ms >
                      kGroupProbeQueueGrowthMs;
  // What the link delivered while the step was up: the peak of sliding
  // 50 ms windows ending at the reports of the step's window. The peak,
  // not the average: the windows the step's own burst shadows read low,
  // and the windows before the burst took effect read the link - the max
  // is the link. Every verdict below reads this.
  int64_t peak = 0;
  for (const auto& [index, probe_at_start] : probe.probe_before) {
    PathRuntime* member = paths_[index].get();
    if (member->phase == PathPhase::kActive &&
        GroupRoot(group_parent_, static_cast<int>(index)) == probe.root) {
      peak += PeakDeliveredKbps(*member, kRefusedReaskWindowMs,
                                probe.start.ms(), now.ms());
    }
  }
  // A step the link carried, judged by the link itself: the peak delivery
  // reached 0.9 of the ask. The media on its own cannot carry the verdict
  // (it was flowing before the step and flows after it), so a verdict
  // read out of sent-against-delivered over the whole window reads the
  // media's own delivery and "carries" every step, including one the link
  // refused - the climb that follows then rebuilds the cap the write had
  // just corrected, and the two loop.
  const bool carried = conclusive && !queued &&
            peak >= static_cast<int64_t>(0.90 * static_cast<double>(probe.ask_kbps));
  if (queued) {
    ++estimate_counters_.group_probes_unissued;
    RTC_LOG(LS_VERBOSE) << "GPROBE root " << probe.root
                        << " unissued queued qd " << probe.queue_delay_before_ms
                        << "->" << queue_delay_now
                        << " padding=" << padding_sent
                        << " asked=" << probe.padding_asked_bytes;
  }
  // A demand limited re-ask whose padding went out and whose queue the
  // link could not drain is a conclusion, not a non-answer: the step
  // asked past the link and the link said so by queueing. The members
  // were not pushing against the cap, so nothing of theirs competes with
  // the answer - what the link delivered while the step was up is what
  // the link carries, and the cap is written from its peak at the shared
  // bottleneck's headroom - the same write a saturated sighting makes,
  // for the same reason: the delivery understates a link a queue just
  // drained, and the encoder target spends the cap minus its own margin,
  // so the wire settles a few percent under the link instead of right on
  // it. Writing 0.9 of the peak instead parked the cap at 0.72x the link,
  // and the 1440p and 4k budgets - priced from the cap - fell a few
  // percent short of their rungs for good. This is the correction that
  // does not wait for a loss window to fill: the ask went out, the answer
  // came back, the cap moves - down when the link shrank under the
  // claim, and up when the claim was sitting below a link the ask only
  // now tested. (A carried verdict never gets here: a step the link
  // carried does not queue.) There is no cap-relative dead zone on
  // purpose: one that refuses writes within 20% of the claim pins the
  // cap below 1.125x the link forever. What keeps this from oscillating
  // instead: the written value is the link's own delivery, the carried
  // keep-the-raise lands on the same side of the pin, and the re-ask
  // after a write waits the recheck period, so the ladder reads a stable
  // budget rather than a per-step verdict.
  if (conclusive && queued && probe.demand_limited && peak > 0) {
    ++estimate_counters_.group_probes_refused;
    const int64_t refused = static_cast<int64_t>(
        config_.bottleneck_cap_headroom * static_cast<double>(peak));
    // The ceiling of a group cap is the group's own bound, not the per
    // path one: a link of 15000 delivers its peak through two members
    // and the cap prices 16500.
    cap->second = static_cast<int>(std::clamp<int64_t>(
        refused, BackoffFloorKbps(), kMaxGroupCapKbps));
    group_cap_written_at_.insert_or_assign(probe.root, now);
    group_cap_unproven_.erase(probe.root);
    ++estimate_counters_.cap_writes_refused_reask;
    // A write that moved the cap is a correction in progress: re-ask at
    // the probe cooldown, so the next slot goes to the next group still
    // claiming room on this link - a cut of a set in several bottleneck
    // groups is corrected one probe per group, and a recheck period
    // between them would stretch the whole correction past the switch
    // budget. A write that re-banked the cap it started from (within
    // five percent of it - the read noise of a saturated link) is the
    // pin answering the same question with the same number - the group
    // is converged, and probing it every cooldown is a burst on the
    // link every couple of hundred milliseconds that costs the display
    // its continuity for nothing: wait the recheck period.
    const bool settled =
        std::abs(static_cast<int64_t>(cap->second) -
                 static_cast<int64_t>(probe.cap_before_kbps)) *
            20 <=
        static_cast<int64_t>(probe.cap_before_kbps);
    next_group_probe_not_before_ =
        MsAfter(now, settled ? config_.demand_cap_recheck_ms
                             : config_.probe_cooldown_ms);
    RTC_LOG(LS_VERBOSE) << "EST group " << probe.root << " cap "
                        << probe.cap_before_kbps << "->" << cap->second
                        << " refused-reask peak=" << peak
                        << " pushed=" << sent_rise;
    return;
  }
  if (!conclusive || queued) {
    ++estimate_counters_.group_probes_unissued;
    RTC_LOG(LS_VERBOSE) << "GPROBE root " << probe.root
                        << " unissued sent=" << sent_rise
                        << " delivered=" << static_cast<int64_t>(delivered_rise)
                        << " share="
                        << (probe.padding_asked_bytes > 0
                                ? static_cast<double>(padding_sent) /
                                      static_cast<double>(probe.padding_asked_bytes)
                                : 0.0)
                        << " padding=" << padding_sent
                        << " asked=" << probe.padding_asked_bytes;
    // The step never spoke, so it restores the cap it started from -
    // unless the cap was written after the step began: a newer
    // sighting's evidence outranks this probe's non-verdict.
    const auto written = group_cap_written_at_.find(probe.root);
    if (written == group_cap_written_at_.end() || written->second <= probe.start) {
      cap->second = probe.cap_before_kbps;
    }
    next_group_probe_not_before_ = MsAfter(now, config_.probe_cooldown_ms);
    return;
  }
  if (carried) {
    ++estimate_counters_.group_probes_carried;
    group_probe_failures_[probe.root] = 0;
    // The link carried the ask, and the delivery it demonstrated while
    // doing so is a measurement of the link: the cap is written from it
    // at the shared bottleneck's headroom - the same semantics a
    // saturated sighting writes, for the same reason (the delivery
    // understates a link a queue just drained, and the encoder target
    // spends the headroom minus its own margin, so the wire settles just
    // under the link). Without the write a carried step only keeps its
    // small `step` raise, and the honest cap the refused writes leave
    // behind can never be climbed out of: the next rung's budget prices
    // from the cap, and the rung needs the headroom to be affordable at
    // all.
    const int64_t proven = static_cast<int64_t>(
        config_.bottleneck_cap_headroom * static_cast<double>(peak));
    const int64_t raised = std::max<int64_t>(cap->second, proven);
    if (raised != cap->second) {
      cap->second = static_cast<int>(std::clamp<int64_t>(
          raised, BackoffFloorKbps(), kMaxGroupCapKbps));
      group_cap_written_at_.insert_or_assign(probe.root, now);
      group_cap_unproven_.erase(probe.root);
    }
    // A carried step proves what its members pushed - no more. When the
    // step's push did not reach the raised cap (media priority in the
    // scheduler), the excess it raised is still an ask the wire never
    // answered, and the overdrive sighting keeps its license to correct
    // it. A failed step's write below is a delivery measurement and
    // counts as proof.
  }
  RTC_LOG(LS_VERBOSE) << "GPROBE root " << probe.root
                      << (carried ? " carried" : " failed")
                      << " sent=" << sent_rise
                      << " delivered=" << static_cast<int64_t>(delivered_rise)
                      << " peak=" << peak
                      << " ask=" << probe.ask_kbps
                      << " padding=" << padding_sent
                      << " asked=" << probe.padding_asked_bytes
                      << " cap_before=" << probe.cap_before_kbps
                      << " asked=" << cap->second - probe.cap_before_kbps;
  if (carried) {
    // The link carried the step: the group's members jointly delivered
    // `cap` worth of traffic, which is evidence about them as well. Their
    // estimates follow the cap so a light encoder - one whose demand never
    // saturates a path on its own - still counts the proven capacity.
    group_cap_written_at_.insert_or_assign(probe.root, now);
    const double grown =
        static_cast<double>(cap->second) / probe.cap_before_kbps;
    if (grown > 1.0) {
      for (const auto& owned : paths_) {
        if (owned->phase != PathPhase::kActive ||
            GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned))) !=
                probe.root) {
          continue;
        }
        owned->capacity_kbps = std::clamp(
            static_cast<int>(owned->capacity_kbps * grown),
            BackoffFloorKbps(), config_.path_rate_ceiling_kbps);
        owned->known_capacity_kbps = owned->capacity_kbps;
      }
    }
    // A demand limited group nobody is asking for more room from re-asks
    // at the recheck period, not back to back: its step proved the room
    // was real, and there is no next rung to buy with it. A group the
    // quality policy is looking through (`bandwidth_limited`) keeps the
    // back to back cadence - that chain is what climbs to the next rung's
    // requirement inside the switch budget.
    if (probe.demand_limited && !quality_.bandwidth_limited()) {
      next_group_probe_not_before_ =
          MsAfter(now, config_.demand_cap_recheck_ms);
    }
    return;  // The link took the step; the raised cap stays.
  }
  next_group_probe_not_before_ = MsAfter(now, config_.probe_cooldown_ms);
  // The step did not come back, and it was conclusive - its padding went
  // out. What the group delivered lately is what this link carries, plus
  // the headroom: the cap comes down to that, no matter how high the
  // previous probes had run it. A link that shrank is caught in one
  // failed step this way.
  int64_t delivered_kbps = 0;
  for (const auto& owned : paths_) {
    if (owned->phase != PathPhase::kActive ||
        GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned))) != probe.root) {
      continue;
    }
    const double loss_compensation =
        1.0 / (1.0 - std::clamp(owned->random_loss_floor, 0.0, 0.5));
    delivered_kbps += static_cast<int64_t>(
        LatestAckedKbps(*owned, kAckedMidMs) * loss_compensation);
  }
  const int64_t justified = static_cast<int64_t>(
      config_.bottleneck_cap_headroom * delivered_kbps);
  // A step can fail its ask and still be the best measurement of the link
  // the set has: the ask is a rung's price, and a link that delivers 90%
  // of a step priced above it has proven, at its peak, more than the cap
  // claimed when the step went out. Writing such a step down to the
  // settled delivery average throws the peak away and pins the cap below
  // the link - the climb back then waits for the next refused re-ask or a
  // sighting to crawl. The peak the step itself produced outranks the
  // average; the cap follows it, bounded by the cap it questioned and the
  // group bound. A step whose peak stayed under the cap keeps the plain
  // delivery write - that link really did shrink under the claim.
  const int64_t proven_up = static_cast<int64_t>(
      config_.bottleneck_cap_headroom * static_cast<double>(peak));
  if (peak > probe.cap_before_kbps && proven_up > justified) {
    cap->second = static_cast<int>(std::clamp<int64_t>(
        std::min<int64_t>(probe.cap_before_kbps * 2, proven_up),
        BackoffFloorKbps(), kMaxGroupCapKbps));
    group_cap_written_at_.insert_or_assign(probe.root, now);
    group_cap_unproven_.erase(probe.root);
    ++estimate_counters_.cap_writes_probe_up;
    // The step answered with a measurement, not a shrug: the group owns
    // its bottleneck and the cap was wrong, not the grouping.
    group_probe_failures_[probe.root] = 0;
    RTC_LOG(LS_VERBOSE) << "EST group " << probe.root << " cap "
                        << probe.cap_before_kbps << "->" << cap->second
                        << " probe-up peak=" << peak
                        << " pushed=" << sent_rise
                        << " delivered=" << static_cast<int64_t>(delivered_rise);
    return;
  }
  if (justified < BackoffFloorKbps()) {
    // The group cannot even justify the band floor: its shared overload
    // evidence was spurious. Let the paths count separately again.
    DissolveGroup(probe.root, justified, now);
    return;
  }
  cap->second = static_cast<int>(
      std::min<int64_t>(probe.cap_before_kbps, justified));
  group_cap_written_at_.insert_or_assign(probe.root, now);
  ++estimate_counters_.group_probes_failed;
  RTC_LOG(LS_VERBOSE) << "EST group " << probe.root << " cap "
                      << probe.cap_before_kbps << "->" << cap->second
                      << " probe-fail pushed=" << sent_rise
                      << " delivered=" << static_cast<int64_t>(delivered_rise);
  // A step that never comes back, step after step, says this group is not
  // the bottleneck's owner - usually the link is shared with another
  // group whose probes do the work. Its dead cap and its probe padding
  // would strangle the set, so it is taken apart.
  const int failures = ++group_probe_failures_[probe.root];
  if (failures >= 4) {
    DissolveGroup(probe.root, justified, now);
  }
}

int64_t PathController::RttMsOfGroup(int root) const {
  int64_t rtt = 0;
  int members = 0;
  for (const auto& owned : paths_) {
    if (owned->phase == PathPhase::kActive &&
        GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned))) == root) {
      rtt += RttMs(*owned);
      ++members;
    }
  }
  return members > 0 ? rtt / members : config_.default_rtt_ms;
}

void PathController::UpdateBottlenecks(Timestamp now) {
  std::set<std::pair<size_t, size_t>> pairs;
  for (size_t a = 0; a < congested_now_.size(); ++a) {
    for (size_t b = a + 1; b < congested_now_.size(); ++b) {
      pairs.emplace(congested_now_[a], congested_now_[b]);
    }
  }
  for (auto it = co_overuse_last_.begin(); it != co_overuse_last_.end();) {
    if (pairs.count(it->first) == 0 && now - it->second > kCoOveruseMemory) {
      co_overuse_count_.erase(it->first);
      it = co_overuse_last_.erase(it);
    } else {
      ++it;
    }
  }
  for (const auto& pair : pairs) {
    // Paths that are congested together share a queue. The evidence is the
    // per tick congestion check, which no backoff hold silences, so paths
    // of one link are seen together even when their backoffs run out of
    // step. One sighting merges them: a merged group can always grow its
    // cap again on probe evidence, but a split one has its members fight
    // over the same link without knowing it.
    if (++co_overuse_count_[pair] >= 1) {
      const int a = GroupRootCompress(group_parent_, static_cast<int>(pair.first));
      const int b = GroupRootCompress(group_parent_, static_cast<int>(pair.second));
      if (a != b) {
        group_parent_[a] = b;
      }
    }
    co_overuse_last_.insert_or_assign(pair, now);
  }

  std::map<int, std::vector<PathRuntime*>> groups;
  for (const auto& owned : paths_) {
    if (owned->phase == PathPhase::kActive) {
      groups[GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned)))]
          .push_back(owned.get());
    }
  }
  for (const auto& [root, members] : groups) {
    if (members.size() < 2) {
      continue;
    }
    int overloading = 0;
    int delivered_kbps = 0;
    for (PathRuntime* member : members) {
      // The group's limit is what all of its members delivered together,
      // no matter which of them flagged the congestion this tick: a tick
      // where two paths happen to carry the evidence still has to read the
      // whole group's delivery, or the cap collapses to the two paths that
      // happened to speak up.
      const double loss_compensation =
          1.0 / (1.0 - std::clamp(member->random_loss_floor, 0.0, 0.5));
      delivered_kbps +=
          static_cast<int>(LatestAckedKbps(*member, kAckedMidMs) *
                           loss_compensation);
      if (std::find(congested_now_.begin(), congested_now_.end(),
                    IndexOf(*member)) != congested_now_.end()) {
        ++overloading;
      }
    }
    if (overloading >= 2) {
      // A shared bottleneck: what the group delivered together is its
      // limit, not the sum of what each path can do alone. The headroom
      // pays for the encoder target's own margin, so the group runs just
      // under the link once the target is priced.
      //
      // A group that is not pushing against its cap is not proving the
      // cap too high, though: a sighting at a fraction of the cap says
      // "the probes' padding queued up", not "the link shrank" - and
      // writing the cap there turns a demand limited group's estimate
      // into a ratchet. The reset sits just above what the demand
      // happens to be, the ladder follows it down, the demand falls with
      // it, and the next reset cuts again. So the cap is written from the
      // delivery in exactly three cases: the group was pushing at least
      // 90% of what it stood at (or had no cap yet, or nothing measurable
      // on the wire), the sighting cut real delivery - the members lost
      // `group_delivery_loss` of what they pushed, weighted by rate, so a
      // wire that shrank is caught here too and not only by the ladder's
      // carried bar - or this is the group's first cap and the members
      // were not even pushing: a quiet merge then keeps what the members
      // were shaped to, rather than writing 1.1x of a demand the link
      // never even saw.
      int64_t pushed_kbps = 0;
      int64_t shaped_kbps = 0;
      int64_t excess_loss_kbps = 0;
      bool members_losing = false;
      for (PathRuntime* member : members) {
        pushed_kbps += member->sent_kbps;
        // The shaping rate of the previous pass: UpdateAggregate runs
        // after this, so `rate_kbps` is what the members were shaped to
        // when the sighting arrived.
        shaped_kbps += member->rate_kbps;
        excess_loss_kbps += static_cast<int64_t>(
            std::max(0.0, member->loss_ratio - member->random_loss_floor) *
            member->sent_kbps);
        // A quiet merge keeps what the members were shaped to only when
        // the wire is clean: congestion flags with no loss above the
        // floors are the probes' own noise, and the shaped sum is the
        // best bound there is. Flags with real loss behind them mean the
        // shared link is shedding NOW - the members' shaped sum has
        // never been tested against it (ten honest per-path estimates
        // summing to many times one shared uplink, for one) - and the
        // delivery is the only bound that has.
        if (member->loss_ratio - member->random_loss_floor > 0.03) {
          members_losing = true;
        }
      }
      const bool loses_delivery =
          pushed_kbps > 0 && excess_loss_kbps >
              static_cast<int64_t>(config_.group_delivery_loss *
                                   static_cast<double>(pushed_kbps));
      const auto existing = group_cap_kbps_.find(root);
      const bool first = existing == group_cap_kbps_.end();
      // The cap the sighting reads: while a group probe is in flight its
      // raised cap is a question, not an answer - the sighting judges
      // the push against what the group stood at when the step began.
      const int standing_kbps =
          first ? static_cast<int>(shaped_kbps)
                : (GroupProbeInFlight() && GroupProbeRoot() == root
                       ? std::min(existing->second,
                                  GroupProbeCapBeforeKbps())
                       : existing->second);
      const bool pushes_cap =
          pushed_kbps <= 0 ||
          pushed_kbps >= static_cast<int64_t>(
              0.90 * static_cast<double>(standing_kbps));
      // Overdrive sighting: a cap that came out of a quiet merge has never
      // been tested against the link. The members' push window against the
      // delivery window says whether the wire is carrying what they push:
      // a push far over the delivery means the overload is pooling in a
      // queue the cap never saw, and the delivery is the only honest bound.
      // The push window sits half a round trip before the delivery window,
      // so what is compared had the time to arrive. A demand limited group
      // (push == delivery, media fills the paths below the link) never
      // trips this - that is the case the quiet merge exists for.
      const bool unproven = first || group_cap_unproven_.count(root) > 0;
      int64_t overdrive_pushed_kbps = 0;
      int64_t overdrive_delivered_kbps = 0;
      bool overdrive_writes = false;
      if (unproven) {
        for (PathRuntime* member : members) {
          const double loss_compensation =
              1.0 / (1.0 - std::clamp(member->random_loss_floor, 0.0, 0.5));
          const int64_t half_rtt = RttMs(*member) / 2;
          overdrive_pushed_kbps +=
              SentKbpsAt(*member, kOverdriveWindowMs, now.ms() - half_rtt);
          overdrive_delivered_kbps +=
              static_cast<int64_t>(
                  LatestAckedKbps(*member, kOverdriveWindowMs) *
                  loss_compensation);
        }
        overdrive_writes =
            overdrive_delivered_kbps > 0 &&
            overdrive_pushed_kbps >
                static_cast<int64_t>(
                    config_.group_overdrive_ratio *
                    static_cast<double>(overdrive_delivered_kbps));
      }
      if (loses_delivery || pushes_cap || (first && members_losing)) {
        const int before = first ? 0 : existing->second;
        group_cap_kbps_[root] = std::max(
            BackoffFloorKbps(),
            static_cast<int>(config_.bottleneck_cap_headroom * delivered_kbps));
        group_cap_written_at_.insert_or_assign(root, now);
        group_cap_unproven_.erase(root);
        if (loses_delivery && !pushes_cap) {
          ++estimate_counters_.cap_writes_delivery;
        } else {
          ++estimate_counters_.cap_writes_saturated;
        }
        RTC_LOG(LS_VERBOSE) << "EST group " << root << " cap " << before
                            << "->" << group_cap_kbps_[root]
                            << " sighting pushed=" << pushed_kbps
                            << " delivered=" << delivered_kbps
                            << (loses_delivery ? " delivery-loss" : "");
      } else if (unproven && overdrive_writes) {
        const int before = first ? 0 : existing->second;
        group_cap_kbps_[root] = std::max(
            BackoffFloorKbps(),
            static_cast<int>(config_.bottleneck_cap_headroom *
                             overdrive_delivered_kbps));
        group_cap_written_at_.insert_or_assign(root, now);
        group_cap_unproven_.erase(root);
        ++estimate_counters_.cap_writes_overdrive;
        RTC_LOG(LS_VERBOSE) << "EST group " << root << " cap " << before
                            << "->" << group_cap_kbps_[root]
                            << " overdrive pushed=" << overdrive_pushed_kbps
                            << " delivered=" << overdrive_delivered_kbps;
      } else if (first) {
        // A quiet first merge: the members were not pushing against
        // anything yet. Their shaped rates sum to what the set was
        // asking of this link - not evidence about the link, but the
        // best bound there is until a probe reads it - and it does not
        // cut anyone.
        group_cap_kbps_[root] = std::clamp(
            static_cast<int>(shaped_kbps), BackoffFloorKbps(),
            static_cast<int>(kMaxGroupCapKbps));
        group_cap_written_at_.insert_or_assign(root, now);
        group_cap_unproven_.insert_or_assign(root, true);
        ++estimate_counters_.cap_keeps_quiet_merge;
        RTC_LOG(LS_VERBOSE) << "EST group " << root << " cap "
                            << "->" << group_cap_kbps_[root]
                            << " quiet-merge pushed=" << pushed_kbps
                            << " shaped=" << shaped_kbps;
      }
      group_last_shared_overload_.insert_or_assign(root, now);
    } else {
      // The cap itself only grows on the word of a probe
      // (`RaiseGroupCapFromProbe`); nothing to do on a quiet tick.
      auto last = group_last_shared_overload_.find(root);
      if (last != group_last_shared_overload_.end() &&
          now - last->second > Ms(config_.bottleneck_group_decay_ms)) {
        // Long without a shared overload: let the paths count separately.
        // The cap they were sharing is still the last word about the
        // link, though - it was never disproved, only unexercised - so
        // each member keeps at least its share of it instead of falling
        // back to whatever its individual estimate had been eroded to.
        const auto cap = group_cap_kbps_.find(root);
        const int share =
            cap != group_cap_kbps_.end()
                ? static_cast<int>(cap->second / members.size())
                : 0;
        for (PathRuntime* member : members) {
          group_parent_[IndexOf(*member)] = static_cast<int>(IndexOf(*member));
          member->capacity_kbps = std::clamp(
              std::max(member->capacity_kbps, share), BackoffFloorKbps(),
              config_.path_rate_ceiling_kbps);
          member->known_capacity_kbps = member->capacity_kbps;
        }
        group_cap_kbps_.erase(root);
        group_last_shared_overload_.erase(last);
      }
    }
  }
}

PathMetrics PathController::MetricsOf(const PathRuntime& path) const {
  PathMetrics metrics;
  metrics.id = path.id;
  metrics.rtt_ms = RttMs(path);
  // The filtered loss when one has been measured; the raw window only
  // stands in until then.
  metrics.loss_ratio = path.loss_ema < 0 ? path.loss_ratio : path.loss_ema;
  metrics.loss_ema_updates = path.loss_ema_updates;
  metrics.jitter_ms = static_cast<int>(path.jitter_ms);
  // While the estimate is still inside the tolerance window of the band
  // check, report it as in band so the selector does not drop the path for
  // a few ticks of noise.
  metrics.bandwidth_kbps =
      path.below_band_ticks < kBelowBandTicks
          ? std::clamp(path.capacity_kbps, kMinPathBandwidthKbps,
                       kMaxPathBandwidthKbps)
          : path.capacity_kbps;
  metrics.feedback_alive = path.feedback_alive;
  return metrics;
}

void PathController::RunSelection(Timestamp now) {
  PathRuntime* direct =
      direct_id_.has_value() ? Find(*direct_id_) : nullptr;

  // "Direct path first": the direct path is used the moment it is up. It
  // only counts as failed when it did not come up in time, lost its
  // feedback or was evicted, and it may return after it has been stable
  // for a while.
  const bool has_relay_candidates =
      paths_.size() > (direct ? 1u : 0u);
  if (direct && !direct_failed_) {
    const bool up = direct->phase == PathPhase::kReady ||
                    direct->phase == PathPhase::kActive;
    const bool gave_up = !up && started_ && has_relay_candidates &&
                         now - started_at_ >
                             Ms(config_.direct_connect_timeout_ms);
    if (direct->phase == PathPhase::kFailed || direct->phase == PathPhase::kEvicted ||
        gave_up) {
      direct_failed_ = true;
      direct_stable_since_ = Timestamp::MinusInfinity();
    }
  }
  if (direct && direct_failed_) {
    const bool stable =
        (direct->phase == PathPhase::kReady ||
         direct->phase == PathPhase::kActive) &&
        direct->feedback_alive;
    if (!stable) {
      direct_stable_since_ = Timestamp::MinusInfinity();
    } else if (direct_stable_since_.IsMinusInfinity()) {
      direct_stable_since_ = now;
    } else if (now - direct_stable_since_ >= kDirectRecoverTime) {
      direct_failed_ = false;
    }
  }
  const bool direct_in_use =
      direct && !direct_failed_ &&
      (direct->phase == PathPhase::kReady || direct->phase == PathPhase::kActive) &&
      direct->feedback_alive;
  const bool relays_allowed =
      (!direct || direct_failed_ || config_.relay_augmentation) &&
      (!direct || direct_failed_ || !has_relay_candidates ||
       now - started_at_ >= Ms(config_.relay_selection_delay_ms));
  const int limit =
      (direct_in_use && !config_.relay_augmentation)
          ? 1
          : config_.selected_path_count;
  wanted_path_count_ = limit;

  // Which paths may be selected right now.
  std::vector<PathRuntime*> eligible;
  std::vector<PathRuntime*> unstable;
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    if (path.phase != PathPhase::kReady && path.phase != PathPhase::kActive) {
      continue;
    }
    const bool is_relay = !path.is_direct;
    if (is_relay && !relays_allowed) {
      if (path.active) {
        path.active = false;
        path.phase = PathPhase::kReady;
        path.active_since = Timestamp::MinusInfinity();
      }
      continue;
    }
    if (!path.feedback_alive) {
      continue;  // Handled by UpdateMeasurements.
    }
    if (now < path.cooldown_until) {
      continue;
    }
    // The 2-10 Mbps band, with a few ticks of tolerance for the estimate.
    if (!BandwidthInRange(path.capacity_kbps)) {
      ++path.below_band_ticks;
    } else {
      path.below_band_ticks = 0;
    }
    if (path.below_band_ticks >= kBelowBandTicks) {
      if (path.active) {
        Evict(path, "bandwidth left 2-10 Mbps", now);
      }
      continue;
    }
    eligible.push_back(&path);
  }

  // Continuous stability check of the active set.
  std::vector<PathMetrics> active_metrics;
  std::vector<PathRuntime*> active;
  for (PathRuntime* path : eligible) {
    if (path->active) {
      active_metrics.push_back(MetricsOf(*path));
      active.push_back(path);
    }
  }
  if (!active.empty()) {
    const StabilityResult stability =
        EvictUnstablePaths(active_metrics, config_.stability);
    for (PathRuntime* path : active) {
      const auto flagged = std::find_if(
          stability.evicted.begin(), stability.evicted.end(),
          [&](const PathDecision& decision) {
            return decision.metrics.id == path->id;
          });
      if (flagged == stability.evicted.end()) {
        path->unstable_ticks = 0;
        continue;
      }
      // Continuous check: only a path that keeps failing the stability
      // rules is thrown out.
      if (++path->unstable_ticks >= config_.eviction_confirm_ticks) {
        path->unstable_ticks = 0;
        Evict(*path, flagged->reason, now);
      }
    }
  }

  // Select: RTT similar first, then lower loss, direct path first.
  std::vector<PathMetrics> candidates;
  std::vector<PathRuntime*> selectable;
  std::vector<std::string> current_ids;
  for (PathRuntime* path : eligible) {
    if (path->phase != PathPhase::kReady && path->phase != PathPhase::kActive) {
      continue;  // Evicted just now.
    }
    candidates.push_back(MetricsOf(*path));
    selectable.push_back(path);
    if (path->active) {
      current_ids.push_back(path->id);
    }
  }
  std::vector<PathRuntime*> chosen;
  if (!candidates.empty()) {
    SelectionOptions options;
    options.limit = limit;
    if (direct_in_use) {
      options.preferred_id = *direct_id_;
    }
    options.current_ids = current_ids;
    const SelectionResult selection = SelectPaths(candidates, options);
    for (const PathDecision& decision : selection.selected) {
      for (PathRuntime* path : selectable) {
        if (path->id == decision.metrics.id) {
          chosen.push_back(path);
        }
      }
    }
  }

  active_ids_.clear();
  active_count_ = 0;
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    const bool selected =
        std::find(chosen.begin(), chosen.end(), &path) != chosen.end();
    if (selected) {
      if (!path.active) {
        path.active_since = now;
      }
      path.active = true;
      path.phase = PathPhase::kActive;
      path.bottleneck_group = GroupRoot(group_parent_, static_cast<int>(IndexOf(path)));
      active_ids_.push_back(path.id);
      ++active_count_;
    } else if (path.active || path.phase == PathPhase::kActive) {
      path.active = false;
      path.phase = PathPhase::kReady;
      path.active_since = Timestamp::MinusInfinity();
      path.rate_kbps = 0;
      path.capacity_kbps = std::max(path.capacity_kbps, config_.path_rate_floor_kbps);
    }
  }
  if (active_count_ > 0) {
    last_active_at_ = now;
  }
  if (!media_ready_ && active_count_ > 0) {
    media_ready_ = true;
    first_path_ready_at_ = now;
  }
}

void PathController::UpdateAggregate(Timestamp now) {
  aggregate_rate_kbps_ = 0;
  drain_kbps_ = 0;
  double loss_weighted = 0;
  int loss_weight = 0;
  for (const auto& owned : paths_) {
    PathRuntime& path = *owned;
    if (!path.active) {
      continue;
    }
    // A probe step only sends while the step lasts; it is not bandwidth
    // the set can carry, so the drain and the quality decision ignore it.
    const bool probing_now = path.probing && now < path.probe_step_end;
    const int rate = probing_now ? path.probe_rate_kbps
                                 : EffectiveRateKbps(path);
    // While a group probe has the cap raised, the raised cap is a
    // question, not an answer - the same rule the shared sighting reads.
    // The media keeps the rate it was shaped to before the step and the
    // step's padding does the asking: a media burst at the asked-for
    // rate would overflow the very link the step is testing, cost the
    // receiver frames on every probe, and read as evidence against the
    // step. The scheduler still sees the raised cap (that is what fills
    // the step's padding), so the test itself is unchanged.
    const bool probe_holds_cap =
        GroupProbeInFlight() &&
        GroupRoot(group_parent_, static_cast<int>(IndexOf(path))) ==
            GroupProbeRoot();
    const int media_rate =
        probe_holds_cap ? std::min(rate, path.rate_kbps) : rate;
    path.rate_kbps = media_rate;
    aggregate_rate_kbps_ += media_rate;
    drain_kbps_ += media_rate;
    if (rate > 0) {
      loss_weighted += path.loss_ratio * rate;
      loss_weight += rate;
    }
  }
  const double measured_loss =
      loss_weight > 0 ? loss_weighted / loss_weight : 0;
  erasure_loss_ =
      std::clamp(measured_loss * config_.erasure_loss_margin + 0.01,
                 config_.erasure_loss_floor, config_.erasure_loss_cap);

  // A session level total quota bounds the drain on top of the per path
  // clamps. The per path rates may still sum above it: the aggregate media
  // cap (`MediaRateCapKbps`) enforces the total on the wire and the queue
  // pushback folds the rest back into the encoder target.
  if (total_quota_kbps_ > 0 && drain_kbps_ > total_quota_kbps_) {
    drain_kbps_ = total_quota_kbps_;
  }

  // The overhead the media budget has to price: parity and
  // retransmissions are proportional to the media rate, control traffic is
  // a fixed allowance. Probe padding is left out - it is a short, hired
  // burst, and pricing it in would dip the budget below the switch
  // thresholds every time a path looks for spare capacity.
  const int overhead_kbps =
      parity_kbps_ + rtx_kbps_ + config_.control_overhead_kbps;
  priced_overhead_kbps_ = overhead_kbps;
  // A blackout that started after media had been flowing is not a famine:
  // for `blackout_hold_ms` the ladders hold instead of reading the zero
  // usable as evidence, and the bitrate follows the raw budget to the
  // floor. A real dead session outlives the hold and is treated as one.
  const bool blackout = media_ready_ && active_count_ == 0 &&
                        last_active_at_.IsFinite() &&
                        now - last_active_at_ <= Ms(config_.blackout_hold_ms);
  if (blackout) {
    ++estimate_counters_.blackout_holds;
  }
  // The connect ramp: while the set is still climbing toward its wanted
  // size the usable reads a fraction of the link, and a fps ladder fed
  // that fraction walks down two rungs in the first seconds - rungs the
  // ladder then has to buy back one confirmed window set at a time once
  // the links are up. Until the set is complete or the grace is out, the
  // fps ladder holds; the resolution ladder and the bitrate keep reading
  // the budget, so a genuinely starved start still sheds resolution.
  if (!fps_ladder_armed_ && media_ready_) {
    const bool set_complete =
        wanted_path_count_ > 0 &&
        active_count_ >= static_cast<size_t>(wanted_path_count_);
    if (set_complete ||
        now - first_path_ready_at_ >=
            Ms(config_.fps_ramp_grace_ms)) {
      fps_ladder_armed_ = true;
    } else {
      ++estimate_counters_.ramp_holds;
    }
  }
  quality_.Update(drain_kbps_, overhead_kbps, now, ReceiveHealth(now),
                  media_ready_ && fps_ladder_armed_, DeliveredFps(now),
                  /*budget_known=*/!blackout);
}

// The frame rate the wire actually delivered to the receiver's decoder:
// what the media sender's reassembler released over the last full second,
// times the share of those frames the decoder rendered. This is carried
// evidence about the current rung - it never prices the budget and never
// raises a rung - and it is unknown (-1) while the feed is stale or has
// not spanned a second yet.
int PathController::DeliveredFps(Timestamp now) const {
  if (released_history_.empty() ||
      now.ms() - released_history_.back().first > 500) {
    return -1;
  }
  // The oldest sample at least a second old: the window it opens is the
  // longest one the 1.5 s ring can measure.
  auto oldest = released_history_.front();
  for (const auto& sample : released_history_) {
    if (now.ms() - sample.first >= 1000) {
      oldest = sample;
    } else {
      break;
    }
  }
  const int64_t span_ms = now.ms() - oldest.first;
  if (span_ms < 1000) {
    return -1;
  }
  const double released_fps =
      static_cast<double>(released_history_.back().second - oldest.second) *
      1000.0 / static_cast<double>(span_ms);
  const double ratio =
      receive_health_.decode_ratio >= 0 ? receive_health_.decode_ratio : 1.0;
  return static_cast<int>(released_fps * ratio);
}

int PathController::EffectiveRateKbps(const PathRuntime& path) const {
  // The quota is a hard cap and enters here, at the single choke point
  // that feeds the shaping rate, the aggregate drain and the encoder
  // target: clamping in the scheduler alone would leave the encoder
  // producing for a drain the paths no longer carry, and clamping the
  // encoder target alone would leave the scheduler willing to overdrive.
  // 0 = unlimited, so a session without a lease is untouched.
  const int quota = path.quota_kbps;
  const int root = path.bottleneck_group;
  const auto cap = group_cap_kbps_.find(root);
  if (cap == group_cap_kbps_.end()) {
    return quota > 0 ? std::min(path.capacity_kbps, quota) : path.capacity_kbps;
  }
  int64_t capacity_kbps = 0;
  for (const auto& owned : paths_) {
    if (owned->active && owned->bottleneck_group == root) {
      capacity_kbps += owned->capacity_kbps;
    }
  }
  if (capacity_kbps <= 0) {
    return quota > 0 ? std::min(path.capacity_kbps, quota) : path.capacity_kbps;
  }
  // The share of the group cap this path would get at its own estimate.
  // The share is not clamped by the estimate: the cap is what the probes
  // proved the shared link carries, and the estimates of paths that have
  // been backed off to the floor would otherwise keep the whole group from
  // using it. The pace is still a pace - the scheduler only sends what the
  // encoder and the probes produce, spread by these credits.
  const int64_t share =
      static_cast<int64_t>(cap->second) * path.capacity_kbps / capacity_kbps;
  const int rate = static_cast<int>(
      std::min<int64_t>(std::max<int64_t>(share, 0),
                        config_.path_rate_ceiling_kbps));
  return quota > 0 ? std::min(rate, quota) : rate;
}

int PathController::EncoderTargetKbps() const {
  int target = quality_.target().bitrate_kbps;
  const int cap = MediaRateCapKbps();
  if (cap > 0) {
    // At 4K parity has to fit under the peak as well.
    const int media_kbps = media_kbps_;
    const double parity_ratio =
        media_kbps > 0 ? std::clamp(static_cast<double>(parity_kbps_) / media_kbps, 0.02, 2.0)
                       : 0.1;
    const int room = cap - rtx_kbps_ - padding_kbps_ - 300;
    target = std::min(target, static_cast<int>(room / (1.0 + parity_ratio)));
  }
  return std::max(config_.path_rate_floor_kbps, target);
}

int PathController::MediaRateCapKbps() const {
  // Everything the scheduler sends except control traffic stays under what
  // the active paths can drain right now: the group cap has already split
  // the rates of paths that share a link, so `drain_kbps_` is what the
  // wire can actually take. At 4k the transmitted peak bounds it as well.
  // The cap reaches the encoder as part of its target and the scheduler as
  // a token bucket, so an estimate that is briefly optimistic cannot queue
  // a keyframe burst behind a link that is already full.
  int cap = drain_kbps_;
  if (quality_.target().resolution == VideoResolution::k4k) {
    cap = std::min(cap, config_.peak_send_bitrate_kbps -
                            config_.peak_control_reserve_kbps);
  }
  return cap;
}

int PathController::StragglerGraceMs() const {
  int min_rtt = 0;
  int max_rtt = 0;
  for (const auto& owned : paths_) {
    if (!owned->active) {
      continue;
    }
    const int rtt = RttMs(*owned);
    if (min_rtt == 0 || rtt < min_rtt) {
      min_rtt = rtt;
    }
    max_rtt = std::max(max_rtt, rtt);
  }
  // A missing packet is only lost once every path of the set had the time
  // to deliver it: the spread of the round trip times, plus a margin for
  // the pacer and the jitter of the slowest path.
  constexpr int kSpreadMarginMs = 15;
  constexpr int kMaxGraceMs = 120;
  return std::clamp(max_rtt - min_rtt + kSpreadMarginMs,
                    config_.reassembler_straggler_grace_ms, kMaxGraceMs);
}

int PathController::MinActiveRttMs() const {
  int min_rtt = 0;
  for (const auto& owned : paths_) {
    if (!owned->active) {
      continue;
    }
    const int rtt = RttMs(*owned);
    if (min_rtt == 0 || rtt < min_rtt) {
      min_rtt = rtt;
    }
  }
  return min_rtt;
}

std::vector<SchedulerPath> PathController::SchedulerPaths(
    Timestamp now) const {
  std::vector<SchedulerPath> result;
  for (const auto& owned : paths_) {
    // A retired path is absent from the scheduler's paths, which makes it
    // carry control traffic no more and frees its slot. It stays in the
    // controller: `Snapshots` still reports it, for the usage report and
    // the logs.
    if (owned->retired) {
      continue;
    }
    SchedulerPath path;
    path.id = owned->id;
    path.rtt_ms = RttMs(*owned);
    path.loss_ratio = owned->loss_ratio;
    // A probe step only sends while the step lasts. Once it is over the
    // path waits for the reports that judge it, at its normal rate.
    const bool probing_now =
        owned->probing && now < owned->probe_step_end;
    if (probing_now) {
      path.rate_kbps = owned->probe_rate_kbps;
      path.padding = true;
    } else if (owned->active) {
      path.rate_kbps = owned->probing ? EffectiveRateKbps(*owned)
                                      : owned->rate_kbps;
      // While the group probe runs, the group's rates are already raised
      // (the cap holds the step). Padding fills whatever the encoder does
      // not, so the step tests the link itself and not the encoder's
      // appetite.
      if (group_probe_.has_value() &&
          GroupRoot(group_parent_, static_cast<int>(IndexOf(*owned))) ==
              group_probe_->root &&
          now < group_probe_->start + Ms(config_.probe_duration_ms)) {
        path.padding = true;
      }
    }
    path.quota_bound = QuotaBound(*owned);
    result.push_back(path);
  }
  return result;
}

std::vector<std::string> PathController::ActivePathIds() const {
  return active_ids_;
}

std::vector<PathSnapshot> PathController::Snapshots() const {
  std::vector<PathSnapshot> result;
  for (const auto& owned : paths_) {
    const PathRuntime& path = *owned;
    PathSnapshot snapshot;
    snapshot.id = path.id;
    snapshot.is_direct = path.is_direct;
    snapshot.phase = path.phase;
    snapshot.rtt_ms = RttMs(path);
    snapshot.jitter_ms = static_cast<int>(path.jitter_ms);
    snapshot.queue_delay_ms = path.queue_delay_ms;
    snapshot.loss_ratio = path.loss_ratio;
    snapshot.random_loss_floor = path.random_loss_floor;
    snapshot.bandwidth_kbps = path.capacity_kbps;
    snapshot.rate_kbps = path.probing ? path.probe_rate_kbps : path.rate_kbps;
    snapshot.quota_kbps = path.quota_kbps;
    snapshot.retired = path.retired;
    snapshot.acked_kbps = path.acked_kbps;
    snapshot.sent_kbps = path.sent_kbps;
    snapshot.report_expected = path.report_expected;
    snapshot.report_received = path.report_received;
    snapshot.feedback_alive = path.feedback_alive;
    snapshot.probing = path.probing;
    snapshot.active = path.active;
    snapshot.overuse_events = path.overuse_events;
    snapshot.evictions = path.evictions;
    snapshot.evictions_for_loss = path.evictions_for_loss;
    snapshot.last_evict_reason = path.last_evict_reason;
    snapshot.bottleneck_group = path.bottleneck_group;
    snapshot.ready_at = path.ready_at;
    snapshot.active_since = path.active_since;
    result.push_back(snapshot);
  }
  return result;
}

}  // namespace multipath
}  // namespace webrtc
