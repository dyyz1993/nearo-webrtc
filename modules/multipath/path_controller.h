/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_CONTROLLER_H_
#define MODULES_MULTIPATH_PATH_CONTROLLER_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "api/field_trials_view.h"
#include "api/units/timestamp.h"
#include "modules/multipath/multipath_protocol.h"
#include "modules/multipath/path_scheduler.h"
#include "modules/multipath/path_stability.h"
#include "modules/multipath/path_types.h"
#include "modules/multipath/quality_policy.h"

namespace webrtc {
class TrendlineEstimator;

namespace multipath {

enum class PathPhase {
  kIdle,         // Known, not started.
  kHandshaking,  // Path setup round trips in progress.
  kProbing,      // Connected, capacity probe running.
  kReady,        // Capacity known, waiting for a slot.
  kActive,       // Carries media.
  kEvicted,      // Thrown out as unstable; cools down before it may return.
  kFailed,       // Setup failed or path is dead; tried again later.
  kRetired,      // Its lease is gone; kept but never used again. Not a
                 // verdict about the path, so it never recovers on its own.
};

struct ProbeStep {
  int rate_kbps;
  int duration_ms;
};

struct PathControllerConfig {
  int selected_path_count = kSelectedPathCount;

  // Connection.
  // One message round trip per ICE connectivity check and DTLS flight.
  int handshake_round_trips = 4;
  int handshake_retry_ms = 30;
  int handshake_timeout_ms = 300;
  // A path whose setup failed is tried again after this long. A path that
  // was up before keeps its last capacity and is usable as soon as its
  // handshake goes through again.
  int failed_retry_ms = 150;
  // "Direct path first": the direct path gets this long to come up before
  // the session gives up on it and uses the relay set.
  int direct_connect_timeout_ms = 450;
  // Relays are probed in parallel from the start so that they are ready
  // when direct fails or when their bandwidth is needed. They only join
  // once this delay has passed, which gives the probe of most of them time
  // to finish and avoids locking in the first few that happen to answer.
  int relay_selection_delay_ms = 300;
  // Connect probes of paths that share a link measure the link together and
  // every one of them comes back with a fraction of it, so at most this
  // many connect probes run at once. Later probes wait a few milliseconds
  // for a slot, which keeps the connect phase fast and the measurements
  // honest.
  int max_connect_probes = 2;
  // Use relays for bandwidth while the direct path is healthy. With false
  // the relays are kept ready and only take over when direct fails.
  bool relay_augmentation = true;

  // Capacity probe that runs when a path comes up: flat steps of
  // (rate, duration). A step that the path cannot deliver ends the probe
  // and its delivered rate is the capacity. Stepping keeps the queue that
  // the probe builds on a slow path short.
  std::vector<ProbeStep> connect_probe_steps = {{4000, 50}, {10000, 30}};
  // Probe that looks for spare capacity later on: one step at
  // capacity × factor, when the quality policy wants more bandwidth.
  int probe_growth_percent = 250;
  // How many growth probes may run at once across the path set. Paths of
  // one bottleneck group still measure one at a time (`GrowthFlightInGroup`);
  // the cap bounds the padding the probes add while the set looks for room.
  // One at a time serialized a whole sweep of the set behind one round trip
  // per probe, which at a 300 ms RTT kept the estimates of a backed off set
  // at the floor for the better part of a session.
  int max_growth_probes = 1;
  int probe_duration_ms = 40;
  int probe_settle_ms = 25;  // Wait for reports after a step.
  // A step counts as delivered when this much of it arrived (loss
  // compensated).
  double probe_success_ratio = 0.88;
  int probe_cooldown_ms = 60;

  // Rate control.
  int path_rate_floor_kbps = 300;
  int path_rate_ceiling_kbps = kMaxPathBandwidthKbps;
  // Multiplicative decrease on overuse, and how long the path then holds.
  double backoff_factor = 0.85;
  int backoff_hold_rtt_multiples = 2;
  int backoff_hold_extra_ms = 60;
  // Growth per tick while media saturates the path (percent).
  int ambient_growth_percent = 5;
  int loss_window_ms = 1500;
  // Loss above a path's own random loss floor that counts as congestion.
  double excess_loss_backoff = 0.05;
  // Default RTT before the first measurement.
  int default_rtt_ms = 40;

  // Feedback and stability.
  StabilityConfig stability = {};
  // Pings come back every 10 ms and reports every 20 ms, so 100 ms of
  // silence is already (1 - 0.8 * 0.8)^10, a few per mille at 20% loss on
  // both directions.
  int feedback_timeout_ms = 100;
  // When every active path loses its feedback at the same time - the whole
  // set went silent, which is a link blink or a network hop dropping out,
  // not one path going bad - the verdict waits this much longer than
  // `kFeedbackDeadForRetry`. The paths keep their phases, capacities and
  // the group caps; the pings keep going out at the idle interval, so the
  // moment an echo comes back the next control pass reselects the path
  // without a handshake. An outage that outlives the grace takes the full
  // death path (evict, fail, fresh handshake).
  int feedback_lost_grace_ms = 1000;
  // The frame health messages ride next to the reports (every 20 ms, on
  // every active path, at the acceptance loss rate that leaves many copies
  // per interval). Past this age the last share is stale: it stops being
  // evidence, for a downgrade or for a recovery hold.
  int receive_health_stale_ms = 1000;
  int evicted_cooldown_ms = 2000;
  // A load verdict on the last live path is demoted, not evicted, and a
  // path a load verdict soft-evicted comes back without a handshake once
  // the set has run this thin for this long: a cascade of load verdicts
  // must not black the session out for the full cooldown plus a
  // handshake plus a connect probe.
  int starved_cooldown_ms = 300;
  // How long a total blackout of the path set (usable == 0 after media
  // had been flowing) holds the quality ladders instead of reading as a
  // famine: the display is gone either way, and a ladder that walked
  // down during the gap would cost seconds of climbing to undo.
  int blackout_hold_ms = 1500;
  // How long the fps ladder holds while the path set is still completing
  // its connect ramp after the first path came up. The set's usable
  // reads a fraction of the links until the last path is active; the
  // ladder fed that fraction walks down two rungs and then has to buy
  // them back one confirmed window set at a time. 0 turns the grace off.
  int fps_ramp_grace_ms = 2500;
  // Ticks in a row a path has to fail the stability rules before it is
  // evicted. Loss measured over a short window is noisy; a path must not
  // be thrown out for one unlucky window.
  int eviction_confirm_ticks = 12;
  // A path that keeps overloading although it was backed off to a trickle
  // cannot carry the 2 Mbps band and is evicted.
  int sustained_overuse_ms = 600;

  // Shared bottleneck: paths that overload at the same time share a queue
  // and their bandwidth must not be summed. When members of a group
  // overload together, the group cap is set to what they delivered together
  // times this headroom: delivery underestimates a link that a queue just
  // drained, and the encoder target spends the headroom minus its own
  // margin, so the wire settles just under the link instead of oscillating
  // across it.
  double bottleneck_cap_headroom = 1.10;
  // A group probe raises the group's rates by this percent for one step.
  int group_probe_step_percent = 130;
  int bottleneck_group_decay_ms = 10000;
  // The burst a group probe pushes flags its own members for a round
  // trip after the step: the echoes come back through the probe's own
  // queue. Delay evidence inside that window is about the probe, not
  // the link, and does not back off; loss evidence still does. The
  // window is the step plus the group's RTT plus this tail.
  int probe_burst_tail_ms = 150;
  // A group whose members lose this share of what they push (weighted
  // by rate) is cutting delivery, whatever its cap says: the sighting
  // writes the cap from the delivery even when the group was not
  // pushing at its cap.
  double group_delivery_loss = 0.15;
  // Overdrive sighting (first shared overload of an unproven cap): when
  // the group pushed this many times what came through over the sighting
  // windows, the members are pushing into a queue the link cannot drain -
  // the per path estimates were never tested against the shared link -
  // and the cap is written from the delivery instead of keeping what the
  // members were shaped to. Without it a startup that sums ten honest
  // per path estimates over one 9 Mbps uplink merges with a quiet first
  // sighting (no loss yet, the queue takes the overload), keeps a 36
  // Mbps cap, walks the ladder into 4k, and the collapse that follows
  // costs the picture and then the health hold's whole recovery dwell.
  double group_overdrive_ratio = 1.5;
  // A group probe that could not emit this share of the padding it
  // asked for never reached the link: the step is inconclusive, the cap
  // is restored and the probe retries after its cooldown. This is the
  // demand limited case - the media fills the paths, the scheduler
  // gives media priority, and the step's padding simply does not go
  // out; judging it as a failure cut the cap of every 1440p session to
  // 1.1x its own demand, over and over.
  double probe_conclusive_share = 0.50;
  // A group whose cap sits at its ceiling is not probed again for this
  // long: the quota (or the wire) is the limit, not the link, and
  // re-asking every cooldown only pushed padding nobody could carry.
  int ceiling_recheck_ms = 2000;
  // A group whose members do not push against the cap their probes keep
  // raising is demand limited: the room is real but unused, and asking
  // again at the probe cooldown (sixteen steps a second, each a burst at
  // the raised rate) only floods the shared link the steps ride on. One
  // step per recheck keeps the climb within the switch budget and lets
  // the wire between the steps drain. The recheck applies only while the
  // quality policy is not asking for more bandwidth - a session that
  // needs the next rung asks at the normal pacing below.
  int demand_cap_recheck_ms = 500;

  // Erasure code sizing. The margin prices the gap between the smoothed
  // measured loss and the loss of the window a group actually rides
  // through: a group sized for the average fails exactly when the loss
  // spikes, and every group that fails stalls the decoder until the next
  // key frame.
  double erasure_loss_floor = 0.02;
  double erasure_loss_margin = 1.6;
  double erasure_loss_cap = 0.45;
  // Floor for the quiet time before a missing packet of a protection group
  // counts as lost; the delay spread of the active set raises it.
  int reassembler_straggler_grace_ms = 10;

  // 4K peak: everything except control traffic stays below this on the wire.
  int peak_send_bitrate_kbps = kMax4kPeakBitrateKbps;
  int peak_control_reserve_kbps = 500;
  // Fixed allowance for RTCP, reports and control input when computing the
  // video budget.
  int control_overhead_kbps = 200;

  QualityControllerConfig quality;
};

// Reportable state of one path.
struct PathSnapshot {
  std::string id;
  bool is_direct = false;
  PathPhase phase = PathPhase::kIdle;
  int rtt_ms = 0;
  int jitter_ms = 0;
  int queue_delay_ms = 0;
  double loss_ratio = 0.0;
  double random_loss_floor = 0.0;
  int bandwidth_kbps = 0;  // Capacity estimate.
  int rate_kbps = 0;       // Rate the path is shaped to right now.
  // Send quota of the lease that brought this path, kbps. 0 = unlimited:
  // a lease that wants a path silenced retires it instead.
  int quota_kbps = 0;
  bool retired = false;
  int acked_kbps = 0;
  int sent_kbps = 0;
  // Cumulative receive accounting of the freshest report the peer sent
  // for this path (its view of what we sent). The usage report diffs
  // these into the window's outbound loss.
  uint64_t report_expected = 0;
  uint64_t report_received = 0;
  bool feedback_alive = false;
  bool probing = false;
  bool active = false;
  int overuse_events = 0;
  int evictions = 0;
  // Evictions whose stated reason was a loss that stood out from the set.
  int evictions_for_loss = 0;
  std::string last_evict_reason;
  int bottleneck_group = -1;
  Timestamp ready_at = Timestamp::MinusInfinity();
  Timestamp active_since = Timestamp::MinusInfinity();
  // True when the quota actually binds: a positive quota at or below the
  // capacity estimate. On such a path growth and group probes are
  // suppressed - probing past the quota would measure capacity the
  // control plane forbids using.
  bool quota_bound() const {
    return quota_kbps > 0 && quota_kbps <= bandwidth_kbps;
  }
};

// Estimate-side counters: what the estimator did to itself and to the
// path set, in the terms the acceptance attribution reads (W1 per path
// backoff, W2 merge cut, W3 group probe, evictions and their recovery).
// Exported with `SessionStats` as `estimate_counters`.
struct EstimateCounters {
  // Congestion flags inside a group probe's burst window that the
  // exemption silenced (`probe-burst` in the evidence log).
  uint64_t probe_burst_exemptions = 0;
  // Control passes that found a group at its ceiling and waited instead
  // of probing past the lease (`demand-cap` in the evidence log).
  uint64_t demand_cap_waits = 0;
  // Per path backoffs, by the strength of their evidence: a path that
  // used its credit or lost above its floor cuts to what it delivered
  // (hard); every other backoff only multiplies the estimate (soft).
  uint64_t backoffs_hard = 0;
  uint64_t backoffs_soft = 0;
  // Shared bottleneck cap writes: a saturated sighting (the old rule),
  // a delivery loss sighting, and quiet merges that kept what the
  // members were shaped to.
  uint64_t cap_writes_saturated = 0;
  uint64_t cap_writes_delivery = 0;
  uint64_t cap_keeps_quiet_merge = 0;
  // First shared overload of a quiet-merge cap where the push window
  // overdrove the delivery window: the cap written from what came
  // through instead of what the members were shaped to.
  uint64_t cap_writes_overdrive = 0;
  // Group probe verdicts: the step was carried, it was sent and failed,
  // or it never reached the wire (no conclusion: the cap is restored).
  uint64_t group_probes_carried = 0;
  uint64_t group_probes_failed = 0;
  uint64_t group_probes_unissued = 0;
  // Demand limited re-ask verdicts with a conclusion: the step's padding
  // went out, the queue it left behind says the link could not carry the
  // ask, and the cap was written from what the link delivered while the
  // step was up instead of being restored (`refused-reask` in the evidence
  // log). `group_probes_refused` counts the verdicts, the cap writes count
  // the ones whose delivery was unambiguous enough to write.
  uint64_t cap_writes_refused_reask = 0;
  uint64_t group_probes_refused = 0;
  // Failed group probe steps whose delivery nonetheless peaked above the
  // cap the step questioned: the write follows the peak the step proved
  // instead of folding the cap back to the settled delivery average.
  uint64_t cap_writes_probe_up = 0;
  // Shared bottleneck groups taken apart.
  uint64_t dissolves = 0;
  // Last-live-path load verdicts demoted instead of evicted, and soft
  // evictions readmitted without a handshake once the set ran thin.
  uint64_t demotions = 0;
  uint64_t readmissions = 0;
  // Control ticks that held the quality ladders during a momentary
  // blackout of the path set (usable == 0 inside the hold window).
  uint64_t blackout_holds = 0;
  // Control ticks the fps ladder spent held by the connect ramp grace.
  uint64_t ramp_holds = 0;
};

// Control plane of one endpoint of a multipath session.
//
// `PathController` owns every decision about paths and quality:
//  * brings candidates up (handshake, capacity probe),
//  * keeps ten of them active: RTT similar first, then lower loss, with the
//    direct path first,
//  * evicts unstable paths continuously and replaces them, without letting
//    a uniform 20% loss evict anything by itself,
//  * runs a delay/loss based rate control per path (the GoogCC trendline
//    detector, one per path) and sums the result,
//  * detects paths that share a bottleneck and stops summing their
//    bandwidth,
//  * maps the usable bandwidth on 1080p/1440p/4K with a 40 Mbps 4K peak.
//
// All methods run on the transport queue.
class PathController {
 public:
  class Sink {
   public:
    virtual ~Sink() = default;
    virtual void SendHandshake(const std::string& path_id,
                               uint8_t step,
                               uint8_t total_steps) = 0;
  };

  PathController(PathControllerConfig config,
                 const FieldTrialsView* field_trials,
                 Sink* sink);
  ~PathController();

  PathController(const PathController&) = delete;
  PathController& operator=(const PathController&) = delete;

  void AddCandidate(const std::string& path_id, bool is_direct);
  // Begins the handshake on every candidate.
  void Start(Timestamp now);
  // Begins the handshake on one candidate that was added after `Start`.
  // A path that came with a lease joins the session while it runs.
  void StartPath(const std::string& path_id, Timestamp now);
  // Send quota of a leased path, kbps; 0 = unlimited. The quota enters as
  // usable bandwidth: `EffectiveRateKbps` clamps to it, so the shaping
  // rate, the aggregate drain and the encoder target all derive from the
  // same clamped number and no second discount is taken.
  void SetPathQuota(const std::string& path_id, int quota_kbps);
  // Session level total of what all leased paths together may carry,
  // kbps; 0 = no total cap. Applied to the aggregate drain, which bounds
  // the on wire media cap of the scheduler.
  void SetTotalQuotaKbps(int quota_kbps);
  // The path's lease is gone. Quota 0 and a retired flag: no handshake
  // restarts, not selectable, and the path stays in `paths_` - a lease is
  // not a verdict about the path, so `Evict()`'s cooldown semantics do
  // not apply.
  void RetirePath(const std::string& path_id, Timestamp now);
  // Clears the retired flag of a path that came back in a new lease.
  void RevivePath(const std::string& path_id, int quota_kbps);

  // Events from the session.
  void OnHandshakeAck(const std::string& path_id,
                      const HandshakeMessage& message,
                      Timestamp now);
  void OnPingEcho(const std::string& path_id,
                  const PingEchoMessage& message,
                  Timestamp now);
  void OnReport(const std::string& path_id,
                const PathReportMessage& message,
                Timestamp now);
  // Frame health the receiving endpoint reported. `path_id` is not needed:
  // the message is about the media stream, not about the path it rode in
  // on.
  void OnFrameHealth(const FrameHealthMessage& message, Timestamp now);
  void OnSent(const std::string& path_id, size_t wire_bytes, Timestamp now);
  // Probe padding: counted for the totals, but not for `sent_kbps` - a
  // capacity probe exists to exceed the rate the path was given, and
  // counting it there would read every probe as the path using its whole
  // share.
  void OnProbeSent(const std::string& path_id, size_t wire_bytes,
                   Timestamp now);
  // Bytes the scheduler sent in the last tick, for the overhead estimate.
  void OnSchedulerCounters(uint64_t media_bytes,
                           uint64_t parity_bytes,
                           uint64_t rtx_bytes,
                           uint64_t padding_bytes,
                           Timestamp now);

  // Path setup progress (handshake retries, probe steps). Cheap, meant to
  // run every few milliseconds so that probe steps start and stop on time.
  void FastTick(Timestamp now);
  // Periodic control, every `control_interval_ms`.
  void Tick(Timestamp now);

  // Outputs, read by the session after events and ticks.
  std::vector<SchedulerPath> SchedulerPaths(Timestamp now) const;
  std::vector<PathSnapshot> Snapshots() const;
  std::vector<std::string> ActivePathIds() const;
  int AggregateRateKbps() const { return aggregate_rate_kbps_; }
  // Video bitrate target: what the paths carry minus parity and control.
  int EncoderTargetKbps() const;
  // On wire cap for media, parity, RTX and probes. Never above what the
  // active paths can drain (shared bottlenecks are not summed), and never
  // above the 4k transmitted peak when the 4k step is up. 0 when uncapped.
  int MediaRateCapKbps() const;
  // Quiet time the receiver should allow before a missing packet of a
  // protection group counts as lost: the delay spread of the active set.
  int StragglerGraceMs() const;
  // Smallest round trip of the active set (0 when none is active): the
  // scale of the receiver's dead gap watchdog window.
  int MinActiveRttMs() const;
  double ErasureLoss() const { return erasure_loss_; }
  // Parity + retransmission + control the media budget of this tick was
  // priced against (`quality()` decisions derive from usable - this).
  int PricedOverheadKbps() const { return priced_overhead_kbps_; }
  const QualityController& quality() const { return quality_; }
  // The estimate side's own counters (see `EstimateCounters`), for the
  // stats the demo and the harness export.
  const EstimateCounters& estimate_counters() const {
    return estimate_counters_;
  }
  // The frame health the quality policy reads on this tick: what the peer
  // reported over its window, when the report is fresh enough to count as
  // evidence.
  std::optional<ReceiveHealthInput> ReceiveHealth(Timestamp now) const;
  bool MediaReady() const { return media_ready_; }
  Timestamp FirstPathReadyAt() const { return first_path_ready_at_; }
  bool direct_failed() const { return direct_failed_; }
  size_t active_count() const { return active_count_; }
  int control_interval_ms() const { return control_interval_ms_; }

 private:
  struct ReportSnapshot {
    int64_t time_ms;  // Sender clock, when the report arrived.
    uint64_t received_bytes;
    // Of received_bytes, what the peer counted as kProbe padding: probe
    // verdicts read this, so media in the same window cannot inflate a
    // measurement.
    uint64_t probe_bytes;
    uint32_t expected;
    uint32_t received;
  };

  struct PathRuntime {
    std::string id;
    bool is_direct = false;
    PathPhase phase = PathPhase::kIdle;

    // Lease.
    int quota_kbps = 0;  // 0 = unlimited.
    bool retired = false;

    // Handshake.
    uint8_t hs_step = 0;
    Timestamp hs_next_send = Timestamp::MinusInfinity();
    Timestamp hs_started = Timestamp::MinusInfinity();
    Timestamp retry_at = Timestamp::MinusInfinity();

    // Round trip time.
    bool have_rtt = false;
    double rtt_ms = 0;
    double previous_rtt_ms = 0;
    double jitter_ms = 0;
    double base_rtt_ms = 0;
    std::deque<std::pair<int64_t, double>> rtt_history;
    Timestamp previous_ping_send = Timestamp::MinusInfinity();
    Timestamp previous_echo_arrival = Timestamp::MinusInfinity();

    // Feedback.
    std::deque<ReportSnapshot> reports;
    Timestamp last_feedback = Timestamp::MinusInfinity();
    bool feedback_alive = false;
    Timestamp feedback_lost_at = Timestamp::MinusInfinity();
    // Cumulative counters of the freshest report, for the usage report.
    uint64_t report_expected = 0;
    uint64_t report_received = 0;

    // Send accounting.
    std::deque<std::pair<int64_t, uint64_t>> sent_bytes;
    uint64_t total_sent_bytes = 0;
    // Of which probe padding; kept apart so the data rate the rate control
    // sees stays clean of probe bursts.
    uint64_t total_probe_bytes = 0;

    // Rate control.
    int capacity_kbps = 0;
    // Last measured capacity, kept while the path is down so that it can
    // be used right after it comes back.
    int known_capacity_kbps = 0;
    int rate_kbps = 0;
    int acked_kbps = 0;
    int sent_kbps = 0;
    int queue_delay_ms = 0;
    Timestamp hold_until = Timestamp::MinusInfinity();
    // Set when the path was evicted by a load verdict (a verdict about
    // what the path carried, not about the path): such a path may be
    // readmitted without a handshake once the set runs thin.
    bool soft_eviction = false;
    Timestamp evicted_at = Timestamp::MinusInfinity();
    int overuse_events = 0;
    std::deque<Timestamp> overuse_times;
    Timestamp next_probe_time = Timestamp::MinusInfinity();
    // Last time this path's ambient growth wrote a verbose trace line:
    // the growth fires every control tick while saturated, and a line a
    // tick would flood the verbose log with one cause.
    Timestamp last_ambient_trace = Timestamp::MinusInfinity();

    // Loss.
    double loss_ratio = 0;
    // The loss the stability check sees: a per second smoothing of the
    // measurement windows, so the noise of one window does not evict a
    // healthy path. -1 until the first measurement.
    double loss_ema = -1.0;
    int loss_ema_updates = 0;
    int64_t next_loss_ema_ms = 0;
    double random_loss_floor = 0;
    std::deque<std::pair<int64_t, double>> loss_history;
    int below_band_ticks = 0;

    // Probe.
    std::vector<ProbeStep> probe_steps;
    size_t probe_step = 0;
    bool probing = false;
    bool connect_probe = false;
    // Set while a finished handshake waits for a connect probe slot.
    bool probe_deferred = false;
    int probe_rate_kbps = 0;
    int probe_capacity_before_kbps = 0;
    // Arrival spread of the current step: one step of serialization when
    // the link cannot carry the step rate. The verdict window and the rate
    // it reads are sized by it.
    int probe_step_ser_ms = 0;
    // Total probe padding bytes sent when the current step began.
    uint64_t probe_sent_before = 0;
    // When the first byte of the current step left. The rate the step asks
    // for reaches the scheduler one control tick after the step began, so
    // the emission verdict compares against the window the scheduler
    // actually had the rate, not against the whole step.
    Timestamp probe_first_sent = Timestamp::MinusInfinity();
    // Rate the path carried when its capacity probe started; what arrived
    // above this is room the shared bottleneck cap did not know about.
    int probe_share_before_kbps = 0;
    Timestamp probe_step_start = Timestamp::MinusInfinity();
    Timestamp probe_step_end = Timestamp::MinusInfinity();
    Timestamp probe_step_eval = Timestamp::MinusInfinity();
    // Verdicts postponed while the reports that cover the step window are
    // still on the wire.
    int probe_eval_defers = 0;

    // Stability.
    Timestamp cooldown_until = Timestamp::MinusInfinity();
    int unstable_ticks = 0;
    int evictions = 0;
    int evictions_for_loss = 0;
    std::string last_evict_reason;

    // Selection.
    bool active = false;
    Timestamp ready_at = Timestamp::MinusInfinity();
    Timestamp active_since = Timestamp::MinusInfinity();
    int bottleneck_group = -1;

    std::unique_ptr<TrendlineEstimator> trend;
  };

  int control_interval_ms_ = 25;

  // A running group probe. `root` is the union-find root of the group; the
  // cap is raised for `probe_duration_ms` and judged at `eval_at`.
  struct GroupProbe {
    int root = -1;
    Timestamp start = Timestamp::MinusInfinity();
    Timestamp eval_at = Timestamp::MinusInfinity();
    int cap_before_kbps = 0;
    // The group's delivery rate when the step started; the next step is
    // sized from it, so the probe padding never outruns the link by more
    // than a fraction of what the group is already carrying.
    int64_t delivered_kbps_before = 0;
    // Padding the step asked for: the room between the raised cap and
    // what the members were delivering, over the step duration. A step
    // that could not emit its share of it never tested the link.
    int64_t padding_asked_bytes = 0;
    // The total rate the step asked the link to carry (padding plus the
    // media that was flowing anyway), kbps. The verdict's carried bar
    // reads the link's peak delivery against 0.9 of it: a step that the
    // link carried is a measurement of the link, and a step it did not
    // carry is a refusal - the media on its own cannot carry a verdict,
    // because it was flowing before the step and flows after it.
    int64_t ask_kbps = 0;
    // True when the members were pushing under 90% of the cap when the
    // step began: the room the step asks into is real but unused, and the
    // verdict of such a step is about the cap's claim, not about demand.
    // A queued conclusive step of a demand limited group is the one
    // verdict that reads the link instead of restoring the cap.
    bool demand_limited = false;
    // The deepest member queue when the step began: a step that leaves
    // the members' queue far deeper than this did not measure capacity -
    // it measured the buffer behind the link. The bytes came back, but
    // late, and the media that shared the queue with them paid for it.
    int queue_delay_before_ms = 0;
    // Probe bytes each member had sent when the step started; the
    // padding that actually went out is the rise of these.
    std::map<size_t, uint64_t> probe_before;
    // Bytes each member had sent when the step started. Membership can
    // change while the step runs, so the verdict only reads the members
    // that were in the group at both ends.
    std::map<size_t, int64_t> sent_before;
  };
  // The last control tick with at least one active path: a blackout that
  // started after media had been flowing holds the quality ladders for
  // `blackout_hold_ms` instead of reading as a famine.
  Timestamp last_active_at_ = Timestamp::MinusInfinity();
  // The set size the selection wants: the fast readmission of a
  // soft-evicted path waits for the live set to fall under half of it.
  int wanted_path_count_ = 0;
  std::optional<GroupProbe> group_probe_;
  Timestamp next_group_probe_not_before_ = Timestamp::MinusInfinity();
  // When the whole active set lost its feedback at once (see
  // `feedback_lost_grace_ms`), and minus infinity while any active path is
  // hearing back from its peer.
  Timestamp set_silent_since_ = Timestamp::MinusInfinity();
  // When each group's cap was last written (sighting, quiet merge, probe
  // verdict). An inconclusive probe restores the cap it started with -
  // unless the cap was written after it started: a newer sighting's
  // evidence outranks the probe's non-verdict.
  std::map<int, Timestamp> group_cap_written_at_;
  // The burst window of the group probe that is running or just ran
  // (step + group RTT + tail): the delay evidence of its own members
  // inside the window is about the probe, and the rate control is
  // exempt from it. Loss evidence is not.
  int group_burst_root_ = -1;
  Timestamp group_burst_until_ = Timestamp::MinusInfinity();
  // Consecutive failed group probes per root: a group whose steps never
  // come back is not protecting anything - usually its members share the
  // link with another group whose probes do the work - and is taken
  // apart before its dead cap and its padding strangle the set.
  std::map<int, int> group_probe_failures_;

  PathRuntime* Find(const std::string& path_id);
  PathRuntime& At(size_t index) { return *paths_[index]; }
  size_t IndexOf(const PathRuntime& path) const;

  // Handshake and probes.
  int HandshakeTimeoutMs(const PathRuntime& path) const;
  void StartHandshakeStep(PathRuntime& path, Timestamp now);
  void BeginProbe(PathRuntime& path, Timestamp now);
  int RunningConnectProbes() const;
  // One step above the current estimate, to look for spare capacity of a
  // path that is not known to share a link.
  void StartCapacityProbe(PathRuntime& path, Timestamp now);
  int RunningGrowthProbes() const;
  // Reserves the next moment a growth probe may start.
  void BookGrowthProbeSlot(const PathRuntime& path, Timestamp now);
  void StartProbeStep(PathRuntime& path, Timestamp now);
  void EvaluateProbeStep(PathRuntime& path, Timestamp now);
  void FinishProbe(PathRuntime& path, Timestamp now);
  // A shared bottleneck group is probed as a whole: the group's rates are
  // raised by a step for a few frames, with the scheduler padding whatever
  // the encoder does not fill, and the verdict is the group's delivery.
  // Only a probe that exceeds the link can see it - delivery on its own
  // says nothing when the encoder runs below the link, and a single path
  // cannot push far enough to test a link that several paths share.
  void MaintainGroupProbe(Timestamp now);
  void StartGroupProbe(Timestamp now);
  void EvaluateGroupProbe(Timestamp now);
  // A group probe is asking: its raised cap is hypothetical until the
  // verdict, so sightings of the same root read the cap it started from.
  bool GroupProbeInFlight() const { return group_probe_.has_value(); }
  int GroupProbeRoot() const { return group_probe_.has_value()
                                          ? group_probe_->root
                                          : -1; }
  int GroupProbeCapBeforeKbps() const {
    return group_probe_.has_value() ? group_probe_->cap_before_kbps : 0;
  }
  // True when a growth probe is already running on a path of this
  // bottleneck group: a second one would measure the first one's burst.
  bool GrowthFlightInGroup(int root) const;
  // Takes a shared bottleneck group apart: the paths count separately
  // again and their estimates come down to a share of what the group last
  // justified, so stale individual highs cannot flood the link the group
  // had been protecting.
  void DissolveGroup(int root, int64_t justified_kbps, Timestamp now);
  int64_t RttMsOfGroup(int root) const;
  // Backoff target floor: the rate control never writes an estimate below
  // the usable band, because every member of a shared bottleneck is backed
  // off at the same time and the estimate is what keeps the path usable.
  int BackoffFloorKbps() const {
    return std::max(config_.path_rate_floor_kbps, kMinPathBandwidthKbps);
  }
  // The quota of a leased path actually binds. While it does, growth and
  // group probes are suppressed: their steps are sized from the capacity
  // estimate times a few, so they would push far past the quota and the
  // padding would be exactly the cross machine contention the control
  // plane exists to prevent. Connect probes are exempt - a freshly leased
  // path must be able to measure what it carries even when the quota is
  // below it.
  static bool QuotaBound(const PathRuntime& path) {
    return path.quota_kbps > 0 && path.quota_kbps <= path.capacity_kbps;
  }

  // Measurements.
  int RttMs(const PathRuntime& path) const;
  // Cumulative receive accounting as of `time_ms` (sender clock), read out
  // of the report history. `probe` selects the probe padding bytes instead
  // of all bytes.
  double ReceivedBytesAt(const PathRuntime& path,
                         int64_t time_ms,
                         bool probe = false) const;
  std::pair<double, double> ReportCountersAt(const PathRuntime& path,
                                             int64_t time_ms) const;
  int AckedKbps(const PathRuntime& path, int window_ms, Timestamp now) const;
  // Delivery over the freshest window the reports can measure: the one
  // ending at the newest report. While a shared queue holds the reports
  // back, a window ending at `now` reads as zero exactly when the link is
  // the most loaded - the moment the shared bottleneck cap has to be set
  // from what got through.
  int LatestAckedKbps(const PathRuntime& path, int window_ms) const;
  // The delivery rate's peak over sliding `window_ms` windows ending at
  // every report that arrived inside [from_ms, to_ms], loss compensated
  // with the path's own random floor. The peak, not the average: the
  // windows a group probe's own burst shadows read low, and the windows
  // before the burst took effect read the link - the max is the link.
  int PeakDeliveredKbps(const PathRuntime& path,
                        int window_ms, int64_t from_ms, int64_t to_ms) const;
  int SentKbps(const PathRuntime& path, int window_ms, Timestamp now) const;
  // Data rate (probes excluded) the path pushed over `[end_ms - window_ms,
  // end_ms]` of sender time. The sighting windows end where the evidence
  // does: pushes at the newest report minus half the round trip, when what
  // was pushed in the window had the time to arrive.
  int SentKbpsAt(const PathRuntime& path, int window_ms, int64_t end_ms) const;
  void UpdateLoss(PathRuntime& path, Timestamp now);
  // Appends a data-sent sample (probe bytes excluded) to `path`.
  void RecordSent(PathRuntime* path, size_t wire_bytes, Timestamp now);
  void Evict(PathRuntime& path, const std::string& reason, Timestamp now);
  // Verdicts about what a path carried (load), as opposed to verdicts
  // about the path itself (feedback lost, divergence): the former demote
  // the last live path and soft-evict for a fast readmission, the latter
  // always evict outright.
  static bool IsLoadVerdict(const std::string& reason);

  // Control steps, in order.
  void MaintainHandshakes(Timestamp now);
  void MaintainProbes(Timestamp now);
  void UpdateMeasurements(Timestamp now);
  void RunRateControl(Timestamp now);
  void UpdateBottlenecks(Timestamp now);
  void RunSelection(Timestamp now);
  void UpdateAggregate(Timestamp now);
  // The frame rate the wire carried to the receiver's decoder over its
  // last full second (see `released_history_`), or -1 when unknown.
  int DeliveredFps(Timestamp now) const;
  int EffectiveRateKbps(const PathRuntime& path) const;
  PathMetrics MetricsOf(const PathRuntime& path) const;

  const PathControllerConfig config_;
  const FieldTrialsView* field_trials_;
  Sink* sink_;
  EstimateCounters estimate_counters_;

  std::vector<std::unique_ptr<PathRuntime>> paths_;
  std::optional<std::string> direct_id_;
  bool started_ = false;
  Timestamp started_at_ = Timestamp::MinusInfinity();
  bool direct_failed_ = false;
  Timestamp direct_stable_since_ = Timestamp::MinusInfinity();
  bool media_ready_ = false;
  // Set once the connect ramp is over (the set is complete or the grace
  // ran out); gates the fps ladder the same way `media_ready_` does.
  bool fps_ladder_armed_ = false;
  Timestamp first_path_ready_at_ = Timestamp::MinusInfinity();
  size_t active_count_ = 0;
  std::vector<std::string> active_ids_;

  // Shared bottleneck groups (union find over path indexes).
  std::vector<int> group_parent_;
  std::map<std::pair<size_t, size_t>, int> co_overuse_count_;
  std::map<std::pair<size_t, size_t>, Timestamp> co_overuse_last_;
  std::map<int, int> group_cap_kbps_;
  // Roots whose cap came out of a quiet merge and has not been proven by
  // what the wire delivered since (a delivery sighting, a probe verdict,
  // or an overdrive write): the population the overdrive sighting reads.
  std::map<int, bool> group_cap_unproven_;
  std::map<int, Timestamp> group_last_shared_overload_;
  std::vector<size_t> overusing_now_;
  // Paths with congestion evidence this tick: the delay detector says the
  // queue is growing, or loss stands above the path's own random floor
  // while its delay is inflated. Unlike `overusing_now_` this is not
  // blocked by a backoff hold, so paths that share a queue are seen
  // together even when their backoffs are staggered.
  std::vector<size_t> congested_now_;

  int aggregate_rate_kbps_ = 0;
  // Before this time no growth probe may start, so probes of the paths
  // that share a link run one after another instead of on top of each
  // other.
  Timestamp next_growth_probe_not_before_ = Timestamp::MinusInfinity();
  // Session level total quota of the lease, 0 = none. Applied to
  // `drain_kbps_` after the per path clamps.
  int total_quota_kbps_ = 0;
  // What the active paths can drain right now, probes left out. This is the
  // honest aggregate: rates of paths that share a bottleneck are already
  // split by the group cap of `EffectiveRateKbps`. It prices the encoder
  // target and the on wire cap of everything the scheduler sends.
  int drain_kbps_ = 0;
  double erasure_loss_ = 0.05;
  int priced_overhead_kbps_ = 0;
  // Scheduler counters over the counter window: the front is the newest
  // sample a full window back, the back is the newest sample.
  struct CounterSample {
    int64_t time_ms;
    uint64_t media_bytes;
    uint64_t parity_bytes;
    uint64_t rtx_bytes;
    uint64_t padding_bytes;
  };
  std::deque<CounterSample> counter_history_;
  int media_kbps_ = 0;
  int parity_kbps_ = 0;
  int rtx_kbps_ = 0;
  int padding_kbps_ = 0;

  // Frame health the peer reported, with the cumulative frames_released of
  // the freshest sample (every active path carries the same message, so a
  // sample that does not advance this is a duplicate or a late arrival).
  ReceiveHealthInput receive_health_;
  uint64_t receive_health_sample_ = 0;
  Timestamp receive_health_at_ = Timestamp::MinusInfinity();
  // (time_ms, cumulative frames_released) of every advancing frame health
  // sample, a few seconds deep: the delivered frame rate the quality
  // policy reads as carried evidence (M6-3).
  std::deque<std::pair<int64_t, uint64_t>> released_history_;

  QualityController quality_;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_CONTROLLER_H_
