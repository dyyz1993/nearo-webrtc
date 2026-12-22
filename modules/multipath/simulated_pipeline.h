/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_SIMULATED_PIPELINE_H_
#define MODULES_MULTIPATH_SIMULATED_PIPELINE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "modules/multipath/path_types.h"
#include "modules/multipath/quality_policy.h"

namespace webrtc {
namespace multipath {

struct PipelineSnapshot {
  std::vector<PathMetrics> candidates;
  SelectionResult selection;
  std::vector<PathDecision> active;
  std::vector<PathDecision> evicted;
  QualityTarget quality;
};

// Builds a deterministic candidate pool of about 20 paths, selects 10, then
// applies one instability round and recomputes quality.
//
// Kept for the existing tests; equivalent to running a session with the
// default options below and taking only its snapshot.
PipelineSnapshot RunSimulatedPipeline(uint32_t seed);

std::string PipelineSnapshotJson(const PipelineSnapshot& snapshot);

// Options of the simulated media session that runs on top of the selected
// path set. Everything is deterministic for a given `seed`.
struct SimulatedPipelineOptions {
  uint32_t seed = 7;
  // Uniform independent per packet loss on every path, in both directions,
  // from the first packet on. 0.2 means 20%.
  double loss_ratio = 0.0;
  // Manual mode: pin this resolution and only follow bandwidth with the
  // bitrate. Empty means automatic mode, where the quality policy moves
  // between 720p, 1080p, 1440p and 4k.
  std::optional<VideoResolution> fixed_resolution;
  // Extra ceiling for the encoded media bitrate. 0 means no ceiling beyond
  // what the quality policy allows (8 Mbps for 1080p, 20 for 1440p, and at
  // 4k the 40 Mbps transmitted peak: media plus the parity and
  // retransmission overhead the loss causes, which the encoder target is
  // sized to leave room for).
  int bitrate_cap_kbps = 0;
  // Simulated session length after the connect phase starts.
  int64_t duration_ms = 10000;
  int fps = 30;
  // Signaling exchange before the first path packet leaves.
  int64_t signaling_delay_ms = 80;
};

// How long the connect phase took, step by step. All times are ms since the
// session started; -1 means the step never completed.
struct ConnectStats {
  int64_t signaling_done_ms = -1;
  // First moment a path finished its probe handshake and could carry media.
  int64_t first_path_ready_ms = -1;
  int64_t all_paths_ready_ms = -1;
  // Screen encoder init runs in parallel with signaling.
  int64_t encoder_ready_ms = -1;
  // Capture of the first (key) frame.
  int64_t first_frame_capture_ms = -1;
  // First frame fully received, repaired and decoded: the connect time.
  int64_t first_frame_display_ms = -1;
  double connect_to_first_frame_s = -1;
  // Keyframes captured before one was displayed: loss on the connect path
  // makes the receiver ask again, the way a PLI loop does.
  int first_frame_attempts = 1;
  std::string first_frame_path;
  std::string resolution;
  // What the fps ladder decided for the start budget. The model paces its
  // frames at the configured rate; see `InitialTarget`.
  int fps = 30;
  int bitrate_kbps = 0;
  int active_paths = 0;
  // The selected path with the lowest RTT acts as the direct path.
  std::string direct_path_id;
  bool direct_path_selected = false;
};

// One row per simulated second.
struct ThroughputSample {
  int64_t time_ms = 0;
  std::string resolution;
  // What the quality policy asked for, including the bitrate cap.
  int encoder_target_kbps = 0;
  // What the encoder actually produced this second.
  int media_kbps = 0;
  int parity_kbps = 0;
  int retransmission_kbps = 0;
  // Everything that went onto the paths: media + parity + retransmissions.
  int wire_kbps = 0;
  // Bytes that reached the controller side.
  int delivered_kbps = 0;
  int active_paths = 0;
  // Frames that were sent in this second and made it to the decoder in
  // displayable condition.
  double display_fps = 0;
  int frames_dropped = 0;
  // Loss measured on the wire, before parity repair.
  double measured_loss = 0;
  double avg_frame_latency_ms = 0;
};

// Send totals of one path over the whole session.
struct PathThroughput {
  std::string id;
  bool is_direct = false;
  int rtt_ms = 0;
  int bandwidth_kbps = 0;
  double avg_wire_kbps = 0;
  double measured_loss = 0;
  uint64_t packets_sent = 0;
  uint64_t packets_lost = 0;
};

struct SessionEviction {
  int64_t at_ms = 0;
  std::string path_id;
  std::string reason;
};

struct ResolutionStep {
  int64_t at_ms = 0;
  std::string from;
  std::string to;
};

struct SimulatedPipelineResult {
  PipelineSnapshot snapshot;
  SimulatedPipelineOptions options;

  ConnectStats connect;
  std::vector<ThroughputSample> throughput;
  std::vector<PathThroughput> paths;
  std::vector<SessionEviction> evictions;
  std::vector<ResolutionStep> resolution_steps;

  // Session totals.
  double avg_wire_kbps = 0;
  double peak_wire_kbps = 0;
  double avg_media_kbps = 0;
  double peak_media_kbps = 0;
  double avg_display_fps = 0;
  uint64_t frames_captured = 0;
  uint64_t frames_displayed = 0;
  uint64_t frames_dropped = 0;
  // Dropped because they completed after the display deadline: their
  // retransmissions were too late to matter.
  uint64_t frames_dropped_stale = 0;
  // Dropped because parity could not rebuild them in time.
  uint64_t frames_dropped_incomplete = 0;
  uint64_t packets_sent = 0;
  uint64_t packets_lost = 0;
  uint64_t packets_recovered = 0;
  uint64_t packets_retransmitted = 0;
  uint64_t media_bytes = 0;
  uint64_t parity_bytes = 0;
  uint64_t retransmit_bytes = 0;
  // Protection groups that went out with less parity than the loss called
  // for because the parity budget was spent (the scheduler counts the same
  // event as parity_short_groups).
  uint64_t parity_short_groups = 0;
  double avg_frame_latency_ms = 0;
  int64_t peak_frame_latency_ms = 0;
};

// Runs the whole pipeline: candidate selection, eviction, connect phase and
// `options.duration_ms` of media. Same output for the same options.
SimulatedPipelineResult RunSimulatedPipelineSession(
    const SimulatedPipelineOptions& options);

std::string SimulatedPipelineResultJson(const SimulatedPipelineResult& result);

// Human readable, one block of lines.
std::string PipelineResultSummaryText(const SimulatedPipelineResult& result);

// "720p", "1080p", "1440p" and "4k" (any case, "2160p" also works) map to
// their step. "auto" and anything unknown return empty; callers that need to
// tell the two apart should check the text first.
std::optional<VideoResolution> ParseResolution(const std::string& text);

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_SIMULATED_PIPELINE_H_
