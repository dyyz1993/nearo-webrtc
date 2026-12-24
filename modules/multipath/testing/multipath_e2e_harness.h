/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_TESTING_MULTIPATH_E2E_HARNESS_H_
#define MODULES_MULTIPATH_TESTING_MULTIPATH_E2E_HARNESS_H_

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "modules/multipath/path_session.h"
#include "modules/multipath/quality_policy.h"
#include "modules/multipath/testing/harness_network.h"
#include "modules/multipath/testing/simulated_path_network.h"

namespace webrtc {
namespace multipath {
namespace testing {

// A scripted change of the simulated network, `at_ms` after the connect
// command.
struct ScenarioEvent {
  int64_t at_ms = 0;
  std::string label;
  std::function<void(HarnessNetwork&)> action;
  // When set, the display is expected to show this resolution within about
  // a second of the change.
  std::optional<VideoResolution> expect_resolution;
};

struct HarnessOptions {
  std::string name = "sweep";
  // "VP8", "VP9" or "AV1".
  std::string codec = "VP9";
  int fps = 30;
  // false: simulated time, deterministic and fast. true: wall clock time.
  bool real_time = false;
  int duration_ms = 24000;
  // Signaling exchange before the first path packet leaves.
  int signaling_delay_ms = 80;
  uint32_t seed = 7;
  // Uniform random loss on every path in both directions, from the start.
  double loss_ratio = 0.0;
  int relay_count = 20;
  bool has_direct_path = true;
  // false: the direct path is a blackhole from the first packet on.
  bool direct_alive = true;
  bool relay_augmentation = true;
  // Manual mode: keep this resolution, only the bitrate follows bandwidth.
  std::optional<VideoResolution> fixed_resolution;
  // Control runs: pin the framerate at the start value, the fps ladder of
  // the quality policy stays off.
  bool fixed_fps = false;
  int input_rate_hz = 60;
  // Every relay also passes through one more queue of this capacity.
  std::optional<int> shared_bottleneck_kbps;
  // Bandwidth the candidate relays are created with.
  int min_capacity_kbps = 2200;
  int max_capacity_kbps = 9800;
  // When set, the relay candidate RTTs spread over the whole 40..N ms range
  // (same three tier shape, the far tier scaled so at least one candidate
  // sits at N) instead of the fixed 40-219 ms band.
  std::optional<int> max_rtt_ms;
  // When set, every relay candidate RTT is drawn uniformly from this closed
  // [min, max] ms interval, so the whole relay set can be pinned to one
  // delay band. The direct candidate keeps its own delay; run without the
  // direct path when the whole candidate set has to sit in the band.
  std::optional<std::pair<int, int>> relay_rtt_band_ms;
  // Write the displayed frames (960x540, I420) to this Y4M file.
  std::string display_dump_path;
  int display_dump_fps = 2;
  // "sim": the packet level simulation. "udp": real UDP sockets on the
  // loopback interface, real time only; the loss and delay the session sees
  // then come from the kernel (netem), and the shaping flags and scenarios
  // below are rejected.
  std::string wire = "sim";
  // First UDP port of the controlled side in wire "udp"; path `i` of the
  // candidate list binds `udp_port_base + 2i` there and `+ 2i + 1` on the
  // controller side.
  int udp_port_base = 43008;
  // Address the path sockets send to on the udp wire: the peer itself, or
  // the address a link shaper sits on.
  std::string udp_remote_ip = "127.0.0.1";
  std::vector<ScenarioEvent> events;
};

struct NetworkChange {
  int64_t at_ms;
  std::string label;
};

// Encoder and decoder counters, four times a second. Sampled from the send
// and receive stream stats; the JSON export lists them as `stream_stats`.
struct StreamStatsSample {
  int64_t time_ms = 0;
  uint32_t frames_encoded = 0;
  uint64_t total_encode_time_ms = 0;
  int media_bitrate_bps = 0;
  uint32_t frames_decoded = 0;
  uint32_t frames_dropped = 0;
  uint32_t key_frames_decoded = 0;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  uint32_t freeze_count = 0;
  int32_t jitter_buffer_ms = 0;
};

// One line of the session timeline, every 100 ms.
struct TimelineSample {
  int64_t time_ms = 0;
  std::string resolution;
  // The fps the quality policy's ladder is at, applied to the capture and
  // the encoder.
  int policy_fps = 0;
  // The usable bandwidth and the media bitrate the policy decided on this
  // tick. At the 720p floor step the bitrate is the media budget itself
  // (under the 3500 kbps cap), which makes the fps rungs auditable from the
  // timeline.
  int policy_usable_kbps = 0;
  int policy_bitrate_kbps = 0;
  // The filtered media budget the policy's switch decisions read this
  // tick, and the overhead (parity + retransmission + control) the budget
  // was priced against. Evidence for the rung decisions.
  int policy_budget_kbps = 0;
  int policy_overhead_kbps = 0;
  int encoder_target_kbps = 0;
  int aggregate_rate_kbps = 0;
  int active_paths = 0;
  int media_rate_cap_kbps = 0;
  // Bits the controlled side put on all paths towards the controller.
  int send_kbps_1s = 0;
  int send_kbps_100ms = 0;
  int media_kbps_1s = 0;
  int parity_kbps_1s = 0;
  int retransmission_kbps_1s = 0;
  int probe_kbps_1s = 0;
  double display_fps_1s = 0;
  int64_t frame_latency_ms = 0;  // Capture to display of the last frame.
  // Frame health the quality policy read on this tick: the peer reported
  // share of released frames that came out complete or repaired, and how
  // far the slowest frame of its window fell behind the fastest. -1 share
  // until the first report with frames in it.
  double receive_health = -1.0;
  uint32_t receive_health_run = 0;
  int64_t receive_delay_spread_ms = 0;
  uint32_t receive_plis = 0;
  uint32_t receive_window_frames = 0;
  uint32_t receive_incomplete = 0;
  double receive_decode_ratio = -1.0;
  // True while the quality policy's health hold is on: the resolution
  // ladder may not climb. Upgrade latency attribution reads the stretches
  // where this bars the ladder.
  bool policy_health_hold = false;
  // The receiving endpoint's own reassembler frame transport delay level
  // (release time minus wire RTP timestamp): minimum, average and maximum
  // of its window. The level carries the queueing; only its rise above the
  // floor it started at means anything, the stamp base is unknown.
  int64_t recv_delay_min_ms = 0;
  int64_t recv_delay_avg_ms = 0;
  int64_t recv_delay_max_ms = 0;
  double path_loss = 0;
  double erasure_design_loss = 0;
  int encoder_bitrate_kbps = 0;  // What the encoder reports it produces.
};

// State of one path, sampled once a second.
struct PathSample {
  int64_t time_ms = 0;
  std::string id;
  bool is_direct = false;
  bool active = false;
  std::string phase;
  int rtt_ms = 0;
  int jitter_ms = 0;
  int queue_delay_ms = 0;
  // Loss this endpoint measured on the path.
  double loss_ratio = 0;
  // Capacity estimate of the controller.
  int bandwidth_kbps = 0;
  // Rate the path is shaped to.
  int rate_kbps = 0;
  // Bits this endpoint really sent on the path in the last second.
  int wire_send_kbps = 0;
  // What the controller measured and shaped on the path: the acked send
  // rate (peer reports), the rate it pushed (probes excluded) and the
  // shared bottleneck group the path belongs to (-1: none).
  int acked_kbps = 0;
  int sent_kbps = 0;
  int bottleneck_group = -1;
  int evictions = 0;
  std::string last_evict_reason;
};

// What the simulated wire did to one path, over the whole session: the
// ground truth under every lost-packet number the endpoints report. The
// queue dropped column is the tail drop the endpoints never see directly.
struct WirePathStats {
  std::string id;
  uint64_t a_to_b_sent = 0;
  uint64_t a_to_b_delivered = 0;
  uint64_t a_to_b_lost = 0;
  uint64_t a_to_b_queue_dropped = 0;
  uint64_t b_to_a_lost = 0;
  int64_t max_queue_delay_ms = 0;
};

struct DisplayedFrame {
  int64_t at_ms = 0;
  uint32_t rtp_timestamp = 0;
  int64_t capture_to_display_ms = 0;
  int width = 0;
  int height = 0;
  std::string resolution;
};

struct ResolutionSwitch {
  int64_t at_ms = 0;
  int64_t capture_ms = 0;
  std::string from;
  std::string to;
  // Gap in the displayed frames caused by the switch itself.
  int64_t switch_gap_ms = 0;
};

// A stretch of the session during which the displayed resolution did not
// change. `steady_*` leave out the first 500 ms after the switch, in which
// the encoder restarts on a keyframe.
struct PhaseStats {
  std::string resolution;
  int64_t from_ms = 0;
  int64_t to_ms = 0;
  int frames = 0;
  double fps = 0;
  int steady_frames = 0;
  double steady_fps = 0;
  int steady_hitches = 0;   // Gaps of more than 50 ms between frames.
  int steady_freezes = 0;   // Gaps of more than 100 ms between frames.
  int64_t steady_max_gap_ms = 0;
  double steady_avg_latency_ms = 0;
  int64_t steady_p95_latency_ms = 0;
  int send_kbps_peak_1s = 0;
  int send_kbps_peak_100ms = 0;
  int encoder_kbps_avg = 0;
  double encoder_ms_per_frame = 0;  // Real encode time on this machine.
};

struct SwitchCheck {
  std::string label;
  int64_t change_at_ms = 0;
  std::string expected;
  int64_t reached_at_ms = -1;
  int64_t latency_ms = -1;
};

// One rung the fps ladder gave up or climbed. A downgrade is never visible
// on the wire, so the report lists them with the budget that decided
// them, the need and overhead it was priced against, the delivered frame
// rate it read (kCarried moves) and the reason.
struct FpsRungChange {
  int64_t at_ms = 0;
  int from = 0;
  int to = 0;
  int usable_kbps = 0;
  int budget_kbps = 0;
  int need_kbps = 0;
  int overhead_kbps = 0;
  const char* reason = "";
  int delivered_fps = -1;
};

// One resolution rung move of the quality policy, with the budget evidence
// behind it (see `QualityChange`). Exported as `quality_changes` so the
// attribution can line the estimate loop, the budget loop, the verdict and
// the display up per switch.
struct QualityRungChange {
  int64_t at_ms = 0;
  std::string from;
  std::string to;
  int usable_kbps = 0;
  int budget_kbps = 0;
  const char* reason = "";
  int delivered_fps = -1;
};

struct Check {
  std::string name;
  bool passed = false;
  std::string detail;
};

// Every time in the report is relative to the connect command: 0 ms is the
// moment `MultipathSession::Start()` ran, which is also the time base the
// `ScenarioEvent::at_ms` offsets are given in. `connect_at_ms` alone keeps
// the raw clock time of the connect for reference.
struct HarnessReport {
  std::string scenario;
  std::string codec;
  // "sim" (packet level simulation) or "udp" (real sockets, netem).
  std::string wire = "sim";
  bool real_time = false;
  int64_t wall_clock_ms = 0;
  // The run configuration, so a directory of reports can be grouped by it.
  int fps = 0;
  bool fps_adaptation = true;
  int duration_ms = 0;
  double loss_ratio = 0;
  int max_rtt_ms = 0;  // 0: the default candidate RTT tiering was used.
  int relay_candidates = 0;
  int candidate_rtt_min_ms = 0;
  int candidate_rtt_max_ms = 0;
  int candidate_capacity_min_kbps = 0;
  int candidate_capacity_max_kbps = 0;
  // RTT the direct candidate was created with, -1 without a direct path.
  int direct_candidate_rtt_ms = -1;
  // RTT span of the relays that were usable at the end of the session.
  int candidates_rtt_span_ms = 0;

  int64_t connect_at_ms = 0;
  int64_t first_path_ready_ms = -1;
  int64_t first_frame_ms = -1;
  double connect_to_first_frame_s = -1;
  std::string first_frame_path;
  int active_paths_at_connect = 0;
  int max_active_paths = 0;
  double selection_rtt_span_ms = -1;
  // Measured RTT of the paths that were active when the session ended,
  // -1 when none was. `active_rtt_median_ms` is the median over them.
  double active_rtt_min_ms = -1;
  double active_rtt_median_ms = -1;
  double active_rtt_max_ms = -1;
  double selection_loss_median = -1;
  double candidates_loss_median = -1;
  int evictions = 0;
  int evictions_for_loss_alone = 0;
  std::vector<std::string> eviction_reasons;

  std::vector<TimelineSample> timeline;
  std::vector<PathSample> paths;
  std::vector<NetworkChange> network_changes;
  std::vector<DisplayedFrame> frames;
  std::vector<ResolutionSwitch> switches;
  std::vector<FpsRungChange> fps_changes;
  std::vector<QualityRungChange> quality_changes;
  std::vector<PhaseStats> phases;
  std::vector<SwitchCheck> switch_checks;
  // The wire's own accounting per path (see `WirePathStats`); "sim" wire
  // only.
  std::vector<WirePathStats> wire_stats;
  // Encoder/decoder counters every 250 ms (see `StreamStatsSample`).
  std::vector<StreamStatsSample> stream_stats;
  // What the estimator did to itself and to the set (see `EstimateCounters`
  // in path_controller.h), cumulative since connect.
  EstimateCounters estimate_counters;
  // Repair traffic the two endpoints saw: NACKs and PLIs the media sender
  // received from the peer, and the PLIs the receiver's decoder asked for.
  uint64_t nack_received_controlled = 0;
  uint64_t pli_received_controlled = 0;
  uint64_t pli_requested_controller = 0;
  // The receiver's dead gap watchdog: released gaps it gave up on, and the
  // rate limited key frame rescues they produced.
  uint64_t dead_gaps_receiver = 0;
  uint64_t keyframe_requests_receiver = 0;

  int64_t input_sent = 0;
  int64_t input_received = 0;
  int64_t input_expired = 0;
  int64_t input_latency_p50_ms = -1;
  int64_t input_latency_p99_ms = -1;
  int64_t input_latency_max_ms = -1;

  uint64_t frames_captured = 0;
  uint64_t frames_encoded = 0;
  uint64_t frames_displayed = 0;
  uint64_t frames_dropped_by_sender = 0;
  uint64_t packets_lost_on_wire = 0;
  uint64_t packets_recovered_by_parity = 0;
  uint64_t frames_repaired_by_parity = 0;
  uint64_t frames_incomplete_at_receiver = 0;
  uint64_t stale_frames_dropped_by_sender = 0;
  // Sender queue state at the end of the session: packets still queued and
  // the time they need at the current path rates.
  uint64_t queued_packets_at_end = 0;
  int64_t queue_time_ms_at_end = 0;
  uint64_t reassembler_frames_released = 0;
  uint64_t reassembler_frames_complete = 0;
  uint64_t reassembler_stragglers_passed = 0;
  int64_t reassembler_max_hold_ms = 0;
  uint64_t parity_short_groups = 0;
  uint64_t parity_packets_sent = 0;
  // Receiver decoder state at the end of the session.
  uint32_t frames_decoded_receiver = 0;
  uint32_t key_frames_decoded_receiver = 0;
  uint32_t frames_dropped_receiver = 0;
  uint32_t freeze_count_receiver = 0;
  int32_t jitter_buffer_ms_receiver = 0;

  std::vector<Check> checks;
  int checks_passed = 0;

  std::string SummaryText() const;
  std::string ToJson() const;
};

// Runs one scenario and returns its report. Runs the real capture, encoder,
// RTP stack, decoder and renderer of this tree over the simulated paths.
HarnessReport RunMultipathHarness(const HarnessOptions& options);

// Names of the scenarios the acceptance runs point at, in the order they
// are meant to run.
std::vector<std::string> AcceptanceScenarioNames();

// Fills `options` with the settings of a named acceptance scenario:
// "sweep", "loss20", "direct_blackhole", "shared_uplink", "manual_1080p",
// "vp8", "av1" or "real_time". Returns false for an unknown name.
bool BuildScenario(const std::string& name, HarnessOptions* options);

// Command line entry point of the harness. Parses harness flags, runs the
// named scenarios (every acceptance scenario when none is named), writes a
// `<scenario>.json` and a `<scenario>.txt` report per run into `--out_dir`
// and prints the summary of each run to stdout. Returns 0 when the checks of
// every run passed, 1 when a check failed and 2 on a usage error. The
// executable target of the harness keeps its own `main()` and only calls
// this, so the flag handling stays out of the build files.
//
// Flags (a value can also be given as a separate argument):
//   --list                  Print the scenario names and exit.
//   --out_dir=DIR           Where the reports go (default: test output dir).
//   --codec=NAME            VP8, VP9 or AV1.
//   --fps=N                 Starting capture frame rate; the quality
//                           policy's fps ladder adapts from here.
//   --fixed_fps             Pin the framerate at --fps (fps ladder off).
//   --duration_ms=MS        Session length.
//   --real_time             Run on the wall clock instead of simulated time.
//   --loss=FRACTION         Uniform loss on every path from the start.
//   --relays=N              Number of relay candidates.
//   --no_direct             Leave the direct path out.
//   --direct_blackhole      Keep the direct path up but silent.
//   --no_augment            Relays stay on standby until direct fails.
//   --fixed=NAME            720p, 1080p, 1440p or 4k; "none" clears it.
//   --input_rate_hz=N       Control input events per second.
//   --shared_kbps=N         Shared uplink bottleneck for the relays.
//   --min_capacity_kbps=N / --max_capacity_kbps=N   Relay capacity band.
//   --max_rtt_ms=N          Spread the relay candidate RTTs over 40..N ms
//                           (default: the fixed 40-219 ms three tier band).
//   --relay_rtt_ms=MIN:MAX  Draw every relay candidate RTT uniformly from
//                           the closed [MIN, MAX] ms interval, so the whole
//                           relay set sits in one delay band. Combine with
//                           --no_direct when the direct path, whose delay
//                           is not part of the band, must not take part.
//   --seed=N                Random seed of the candidate set and the wire.
//   --wire=KIND             "sim" (default): packet level simulation.
//                           "udp": real UDP sockets on loopback; forces
//                           --real_time, and the shaping flags (--event,
//                           --shared_kbps, --direct_blackhole, --loss and
//                           the scenarios that script changes) are rejected:
//                           the loss and delay come from the kernel (netem).
//   --udp_port_base=N       First UDP port of the controlled side on
//                           --wire=udp (default 43008).
//   --udp_remote_ip=N.N.N.N Address the sockets send to on --wire=udp:
//                           the peer itself (default 127.0.0.1), or the
//                           address a link shaper sits on.
//   --dump[=FPS]            Write a y4m of the displayed frames.
//   --event=MS:KIND[:PATH[:VALUE]]   Extra scripted change, where KIND is
//                            capacity, loss, up, down or shared, PATH is a
//                            path id or "*" for every path, and VALUE is the
//                            new capacity or loss.
int RunMultipathHarnessMain(int argc, char* argv[]);

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_TESTING_MULTIPATH_E2E_HARNESS_H_
