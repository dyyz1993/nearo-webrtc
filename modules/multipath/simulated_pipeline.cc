/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/simulated_pipeline.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "modules/multipath/erasure_coder.h"
#include "modules/multipath/path_selector.h"
#include "modules/multipath/path_stability.h"

namespace webrtc {
namespace multipath {
namespace {

// Protection group shape and parity budget of the real scheduler, from
// path_scheduler.h: groups close at the frame end or after this many media
// packets, parity is sized so a group is lost with at most this probability,
// and parity pays from a token budget fed by a share of the media bytes plus
// a floor rate.
constexpr int kMaxGroupMedia = 170;
constexpr double kParityFailureTarget = 1e-4;
constexpr double kParityShareOfMedia = 0.82;  // ~45% of media + parity.
constexpr int kParityFloorKbps = 3000;
constexpr int64_t kParityBurstBytes = 120000;
// Framing overhead of one parity packet (multipath_protocol.h).
constexpr int kParityHeaderBytes = 22;
constexpr int kPacketBytes = 1200;
// Screen content: a keyframe every 2 s, and it is about this multiple of an
// average frame.
constexpr int64_t kKeyframeIntervalMs = 2000;
constexpr double kKeyframeFactor = 6.0;
// Encoder init overlaps the signaling exchange.
constexpr int64_t kEncoderInitMs = 150;
// A frame that has not completed this long after capture is dropped even if
// a retransmission could still fix it: by then a dozen newer frames have
// been shown, and the next keyframe resyncs the decoder.
constexpr int64_t kDisplayCutoffMs = 500;
// The quality decision is refreshed at this cadence, which is also the
// shortest time a higher resolution step has to hold before the switch.
constexpr int64_t kQualityUpdateMs = 200;
// The 4k transmitted peak prices, on top of parity, a share for the
// retransmission rounds parity cannot save and a margin for the
// window-to-window variance of the loss and the frame-size mix. The parity
// share itself is priced with the group shape above at the rate being sized.
constexpr double kRetransmissionShareOfMedia = 0.03;
constexpr double kOverheadMarginShareOfMedia = 0.05;

constexpr int kDecode720pMs = 5;
constexpr int kDecode1080pMs = 8;
constexpr int kDecode1440pMs = 14;
constexpr int kDecode4kMs = 25;

int DecodeMs(VideoResolution resolution) {
  switch (resolution) {
    case VideoResolution::k720p:
      return kDecode720pMs;
    case VideoResolution::k1080p:
      return kDecode1080pMs;
    case VideoResolution::k1440p:
      return kDecode1440pMs;
    case VideoResolution::k4k:
      return kDecode4kMs;
  }
  return kDecode720pMs;
}

class Lcg {
 public:
  explicit Lcg(uint32_t seed) : state_(seed == 0 ? 1 : seed) {}

  uint32_t Next() {
    state_ = state_ * 1664525u + 1013904223u;
    return state_;
  }

  int Range(int min_value, int max_value) {
    const uint32_t span = static_cast<uint32_t>(max_value - min_value + 1);
    return min_value + static_cast<int>(HighBits() % span);
  }

  // True with probability `probability` (four decimal digits of resolution).
  // The draws come from the high bits of the state: the low bits of this
  // generator have a short period, which showed up as systematic bursts of
  // lost packets when they were used directly.
  bool Event(double probability) {
    if (probability <= 0.0) {
      return false;
    }
    if (probability >= 1.0) {
      return true;
    }
    return static_cast<double>(HighBits() % 10000u) < probability * 10000.0;
  }

 private:
  // Well mixed bits of the state.
  uint32_t HighBits() { return Next() >> 16; }

  uint32_t state_;
};

// One path during the simulated session.
struct SimPath {
  PathMetrics metrics;
  bool is_direct = false;
  bool up = true;
  // When the probe handshake of the connect phase completed.
  int64_t ready_at_ms = 0;
  // Measurement buckets of the current second, reset at every boundary.
  uint64_t sec_packets_sent = 0;
  uint64_t sec_packets_lost = 0;
  // Smoothed loss the stability check sees, so the noise of one second of
  // packets on one path does not evict a healthy path. -1 until the first
  // measurement.
  double loss_ema = -1.0;
  // Session totals.
  uint64_t total_packets_sent = 0;
  uint64_t total_packets_lost = 0;
  uint64_t media_bytes = 0;
  uint64_t parity_bytes = 0;
  uint64_t retransmit_bytes = 0;
};

struct FrameOutcome {
  bool displayed = false;
  // Completed after the display cutoff: newer frames won.
  bool past_cutoff = false;
  // Even the retransmission could not rebuild a protection group.
  bool incomplete = false;
  int64_t display_ms = -1;
  int64_t latency_ms = -1;
  std::string last_path;
  uint64_t packets_sent = 0;
  uint64_t packets_lost = 0;
  uint64_t packets_recovered = 0;
  uint64_t retransmitted = 0;
  // Parity packets the budget could not afford.
  int parity_short = 0;
  int64_t media_bytes = 0;
  int64_t parity_bytes = 0;
  int64_t retransmit_bytes = 0;
  // Media bytes that reached the receiver, repaired ones included.
  int64_t delivered_bytes = 0;
};

// Parity token budget: the model of the scheduler's parity allowance. Every
// group closure refills the budget with a share of the group's media bytes
// plus a floor rate, and parity pays from the budget, so the sustained
// parity overhead stays near 45% of media + parity while small frames still
// get the parity they need.
struct ParityBudget {
  double tokens_bytes = 0;
  int64_t last_refill_ms = 0;

  void Refill(int64_t now_ms, int64_t media_bytes) {
    const int64_t elapsed_ms = std::max<int64_t>(0, now_ms - last_refill_ms);
    tokens_bytes += kParityShareOfMedia * media_bytes +
                    kParityFloorKbps * 125.0 * elapsed_ms / 1000.0;
    tokens_bytes =
        std::min<double>(tokens_bytes, static_cast<double>(kParityBurstBytes));
    last_refill_ms = now_ms;
  }

  int Affordable() const {
    return static_cast<int>(tokens_bytes /
                            (kPacketBytes + kParityHeaderBytes));
  }

  void Spend(int parity_packets) {
    tokens_bytes -= parity_packets * (kPacketBytes + kParityHeaderBytes);
  }
};

// Simulates one frame: packets are spread over the usable paths by bandwidth
// share, each packet can be lost, protection groups are repaired by parity,
// and whatever still misses goes out as exactly one retransmission round.
// Old retransmissions never block the stream: a frame that misses the
// display cutoff is dropped and the next keyframe resyncs the decoder.
FrameOutcome SimulateFrame(int64_t t_capture,
                           int64_t bytes,
                           int decode_ms,
                           int64_t display_cutoff_ms,
                           double loss_ratio,
                           ParityBudget* budget,
                           std::vector<SimPath>* paths,
                           Lcg* rng) {
  FrameOutcome out;
  out.media_bytes = bytes;

  std::vector<size_t> usable;
  for (size_t i = 0; i < paths->size(); ++i) {
    const SimPath& path = (*paths)[i];
    if (path.up && path.ready_at_ms <= t_capture) {
      usable.push_back(i);
    }
  }
  if (usable.empty()) {
    out.incomplete = true;
    return out;
  }

  const int packet_count = std::max<int>(
      1, static_cast<int>((bytes + kPacketBytes - 1) / kPacketBytes));

  // Which path each packet rides on, walking the cumulative bandwidth so the
  // split follows the capacity share.
  std::vector<int64_t> cumulative;
  cumulative.reserve(usable.size());
  {
    int64_t acc = 0;
    for (size_t idx : usable) {
      acc += std::max(1, (*paths)[idx].metrics.bandwidth_kbps);
      cumulative.push_back(acc);
    }
  }
  auto assign = [&](int count) {
    std::vector<size_t> target(count);
    for (int j = 0; j < count; ++j) {
      const int64_t mark =
          static_cast<int64_t>((j + 0.5) * cumulative.back() / count);
      size_t k = 0;
      while (k + 1 < cumulative.size() && cumulative[k] <= mark) {
        ++k;
      }
      target[j] = usable[k];
    }
    return target;
  };

  auto size_of = [&](int packet) {
    const int64_t begin = static_cast<int64_t>(packet) * kPacketBytes;
    return std::min<int64_t>(kPacketBytes,
                             std::max<int64_t>(1, bytes - begin));
  };
  auto group_bytes_of = [&](int first, int last) {
    return size_of(last - 1) +
           static_cast<int64_t>(last - first - 1) * kPacketBytes;
  };

  const std::vector<size_t> media_path = assign(packet_count);

  // Per path load of this frame. The bytes decide the serialization time,
  // which is what queueing a burst on a rate limited path looks like; every
  // packet of the path shares one jitter sample.
  struct PathLoad {
    int64_t bytes = 0;
    int64_t jitter_ms = 0;
    int64_t one_way_ms = 0;
  };
  std::vector<PathLoad> load(paths->size());
  for (size_t idx : usable) {
    const PathMetrics& metrics = (*paths)[idx].metrics;
    load[idx].jitter_ms = rng->Range(0, std::max(0, metrics.jitter_ms));
    load[idx].one_way_ms = metrics.rtt_ms / 2;
  }

  // Media packets: size, loss, wire counters.
  std::vector<bool> media_lost(packet_count);
  std::vector<int64_t> arrival(packet_count, -1);
  for (int j = 0; j < packet_count; ++j) {
    SimPath& path = (*paths)[media_path[j]];
    const int64_t size = size_of(j);
    load[media_path[j]].bytes += size;
    path.media_bytes += size;
    out.packets_sent++;
    path.total_packets_sent++;
    path.sec_packets_sent++;
    const bool lost = rng->Event(loss_ratio);
    media_lost[j] = lost;
    if (lost) {
      out.packets_lost++;
      path.total_packets_lost++;
      path.sec_packets_lost++;
    }
  }

  // Protection groups of up to kMaxGroupMedia media packets, closed at the
  // frame end: the shape the real scheduler produces. Each group asks for
  // the parity its size and the loss call for, and pays from the token
  // budget; a group that cannot afford full parity goes out short.
  const int group_count =
      (packet_count + kMaxGroupMedia - 1) / kMaxGroupMedia;
  std::vector<int> group_parity(group_count);
  int parity_packet_count = 0;
  for (int g = 0; g < group_count; ++g) {
    const int first = g * kMaxGroupMedia;
    const int last = std::min(first + kMaxGroupMedia, packet_count);
    const int media_count = last - first;
    const int wanted = ReedSolomonCoder::ParityCount(
        media_count, loss_ratio, kParityFailureTarget);
    budget->Refill(t_capture, group_bytes_of(first, last));
    const int parity_count = std::min(wanted, budget->Affordable());
    budget->Spend(parity_count);
    group_parity[g] = parity_count;
    out.parity_short += wanted - parity_count;
    parity_packet_count += parity_count;
  }
  const std::vector<size_t> parity_path = assign(parity_packet_count);

  // Parity packets, spread the same way.
  std::vector<bool> parity_lost(parity_packet_count);
  for (int j = 0; j < parity_packet_count; ++j) {
    SimPath& path = (*paths)[parity_path[j]];
    path.parity_bytes += kPacketBytes;
    out.parity_bytes += kPacketBytes;
    out.packets_sent++;
    path.total_packets_sent++;
    path.sec_packets_sent++;
    const bool lost = rng->Event(loss_ratio);
    parity_lost[j] = lost;
    if (lost) {
      out.packets_lost++;
      path.total_packets_lost++;
      path.sec_packets_lost++;
    }
  }

  // Serialization time per path, from the bytes this frame put on it.
  for (size_t idx : usable) {
    PathLoad& l = load[idx];
    const int64_t bandwidth =
        std::max<int64_t>(1, (*paths)[idx].metrics.bandwidth_kbps);
    l.bytes = l.bytes * 8 / bandwidth;  // ms of serialization
  }

  auto packet_arrival = [&](size_t path_idx) {
    const PathLoad& l = load[path_idx];
    return t_capture + l.one_way_ms + l.jitter_ms + l.bytes;
  };
  for (int j = 0; j < packet_count; ++j) {
    arrival[j] = packet_arrival(media_path[j]);
  }

  // Protection groups: repair with parity, retransmit the rest once.
  int parity_offset = 0;
  for (int g = 0; g < group_count; ++g) {
    const int first = g * kMaxGroupMedia;
    const int last = std::min(first + kMaxGroupMedia, packet_count);
    const int64_t group_bytes = group_bytes_of(first, last);
    const int parity_first = parity_offset;
    const int parity_one_past = parity_offset + group_parity[g];
    parity_offset = parity_one_past;

    int lost_media = 0;
    int64_t complete_at = -1;
    size_t complete_path = media_path[first];
    for (int j = first; j < last; ++j) {
      if (media_lost[j]) {
        ++lost_media;
        continue;
      }
      if (arrival[j] > complete_at) {
        complete_at = arrival[j];
        complete_path = media_path[j];
      }
    }
    int parity_alive = 0;
    for (int j = parity_first; j < parity_one_past; ++j) {
      if (!parity_lost[j]) {
        ++parity_alive;
        const int64_t at = packet_arrival(parity_path[j]);
        if (at > complete_at) {
          complete_at = at;
          complete_path = parity_path[j];
        }
      }
    }
    // A clean group just arrives; up to `parity_alive` losses are repaired
    // by parity; more than that needs the retransmission round.
    if (lost_media == 0) {
      out.delivered_bytes += group_bytes;
    } else if (lost_media <= parity_alive) {
      out.packets_recovered += lost_media;
      out.delivered_bytes += group_bytes;
    } else {
      // Not repairable: one retransmission round on the paths that lost the
      // packets, costing one RTT plus serialization. A retransmission can be
      // lost too; then the frame is given up on.
      bool repaired = true;
      for (int j = first; j < last; ++j) {
        if (!media_lost[j]) {
          continue;
        }
        const size_t idx = media_path[j];
        SimPath& path = (*paths)[idx];
        const int64_t size = size_of(j);
        const int64_t bandwidth =
            std::max<int64_t>(1, path.metrics.bandwidth_kbps);
        const int64_t retx_at =
            arrival[j] + path.metrics.rtt_ms + size * 8 / bandwidth;
        path.retransmit_bytes += size;
        out.retransmit_bytes += size;
        out.retransmitted++;
        // The retransmission is a packet on the wire like any other.
        out.packets_sent++;
        path.total_packets_sent++;
        path.sec_packets_sent++;
        if (rng->Event(loss_ratio)) {
          repaired = false;
          out.packets_lost++;
          path.total_packets_lost++;
          path.sec_packets_lost++;
        } else {
          out.delivered_bytes += size;
          if (retx_at > complete_at) {
            complete_at = retx_at;
            complete_path = idx;
          }
        }
      }
      if (!repaired) {
        out.incomplete = true;
      }
    }
    if (complete_at > out.display_ms) {
      out.display_ms = complete_at;
      out.last_path = (*paths)[complete_path].metrics.id;
    }
  }

  out.display_ms += decode_ms;
  out.latency_ms = out.display_ms - t_capture;
  out.past_cutoff = out.latency_ms > display_cutoff_ms;
  out.displayed = !out.incomplete && !out.past_cutoff;
  return out;
}

double AverageFrameBytes(int media_kbps, int fps) {
  return static_cast<double>(media_kbps) * 1000.0 / 8.0 / std::max(1, fps);
}

// Parity overhead the loss will cause at a given media rate, as a fraction
// of the media rate. The group a frame lands in is the whole frame up to
// kMaxGroupMedia packets, which is what keeps the overhead low at high
// resolutions and higher for small frames.
double ParityOverheadFraction(double loss_ratio, int media_kbps, int fps) {
  if (loss_ratio <= 0.0) {
    return 0.0;
  }
  const double average_bytes = AverageFrameBytes(media_kbps, fps);
  const int media_count = std::min(
      kMaxGroupMedia,
      std::max(1, static_cast<int>((average_bytes + kPacketBytes - 1) /
                                   kPacketBytes)));
  const int parity = ReedSolomonCoder::ParityCount(
      media_count, loss_ratio, kParityFailureTarget);
  return static_cast<double>(parity) / (media_count + parity);
}

// Encoder rate that keeps the transmitted peak of a send window - media plus
// the parity and retransmission overhead the loss causes - at or below
// `transmitted_peak_kbps`, keyframe included. The parity share depends on the
// frame sizes, which depend on the media rate, so the pricing runs to a fixed
// point. Only the 4k step comes through here; the 1080p and 1440p caps are
// encoder caps.
int TransmittedPeakMediaKbps(int transmitted_peak_kbps,
                             double loss_ratio,
                             int fps) {
  auto overhead_ratio_at = [&](int media_kbps) {
    const double fraction =
        ParityOverheadFraction(loss_ratio, media_kbps, fps);
    const double parity =
        fraction > 0.0 ? fraction / std::max(0.01, 1.0 - fraction) : 0.0;
    return parity + kRetransmissionShareOfMedia + kOverheadMarginShareOfMedia;
  };
  int media = MediaKbpsForTransmittedPeak(
      transmitted_peak_kbps, overhead_ratio_at(transmitted_peak_kbps));
  for (int pass = 0; pass < 4; ++pass) {
    media = MediaKbpsForTransmittedPeak(transmitted_peak_kbps,
                                        overhead_ratio_at(media));
  }
  return media;
}

// Resolution and bitrate the encoder starts with: the quality decision for
// the capacity of the active paths, with the parity overhead the configured
// loss will cause already priced in, and the cap applied. At 4k the encoder
// target is also fitted under the transmitted peak. `fps` is the session's
// capture rate and the cap of the policy's fps ladder; this model paces its
// frames at that fixed rate, so a decided fps under it is reported (in the
// snapshot) but does not reschedule the frames.
QualityTarget InitialTarget(int usable_kbps,
                            double loss_ratio,
                            int fps,
                            const std::optional<VideoResolution>& fixed,
                            int bitrate_cap_kbps,
                            int transmitted_peak_media_kbps) {
  QualityTarget target = ChooseQualityForBandwidth(usable_kbps, 0, fps);
  // Price the overhead with the bitrate the first pass produced, then decide
  // again so the wire rate stays under the path capacity.
  const int overhead =
      static_cast<int>(target.bitrate_kbps *
                       ParityOverheadFraction(loss_ratio, target.bitrate_kbps,
                                              fps));
  target = ChooseQualityForBandwidth(usable_kbps, overhead, fps);
  if (fixed) {
    target.resolution = *fixed;
    target.bitrate_kbps =
        std::min(target.bitrate_kbps, MaxBitrateKbpsFor(*fixed));
  }
  if (bitrate_cap_kbps > 0) {
    target.bitrate_kbps = std::min(target.bitrate_kbps, bitrate_cap_kbps);
  }
  if (target.resolution == VideoResolution::k4k) {
    target.bitrate_kbps =
        std::min(target.bitrate_kbps, transmitted_peak_media_kbps);
  }
  target.usable_bandwidth_kbps = usable_kbps;
  return target;
}

// Frame sizes keep the average over a keyframe interval at the target
// bitrate: the keyframe overshoots by `kKeyframeFactor`, so the delta frames
// of the same interval are scaled down by what is left for them.
double FrameBytes(int media_kbps, int fps, int64_t frame_interval, bool keyframe) {
  const double average = AverageFrameBytes(media_kbps, fps);
  const double frames_per_interval =
      static_cast<double>(kKeyframeIntervalMs) / frame_interval;
  double scale = 1.0;
  if (frames_per_interval > kKeyframeFactor + 1.0) {
    scale = (frames_per_interval - kKeyframeFactor) /
            (frames_per_interval - 1.0);
  }
  return static_cast<int64_t>(
      average * (keyframe ? kKeyframeFactor : scale));
}

struct SecondBucket {
  double wire_bits = 0;
  double media_bits = 0;
  double parity_bits = 0;
  double retransmit_bits = 0;
  double delivered_bits = 0;
  int frames_displayed = 0;
  int frames_dropped = 0;
  double latency_sum_ms = 0;
  int64_t latency_max_ms = 0;
};

}  // namespace

PipelineSnapshot RunSimulatedPipeline(uint32_t seed) {
  SimulatedPipelineOptions options;
  options.seed = seed;
  return RunSimulatedPipelineSession(options).snapshot;
}

SimulatedPipelineResult RunSimulatedPipelineSession(
    const SimulatedPipelineOptions& options) {
  Lcg rng(options.seed);
  SimulatedPipelineResult result;
  SimulatedPipelineOptions opts = options;
  opts.loss_ratio = std::min(1.0, std::max(0.0, opts.loss_ratio));
  opts.duration_ms = std::max<int64_t>(0, opts.duration_ms);
  opts.fps = std::max(1, opts.fps);
  opts.signaling_delay_ms = std::max<int64_t>(0, opts.signaling_delay_ms);
  result.options = opts;

  // ---- Topology: candidate pool, selection, first eviction round.
  // The draw sequence here is the one `RunSimulatedPipeline` always had, so
  // the snapshot of a session stays identical to it.
  PipelineSnapshot& snapshot = result.snapshot;
  for (int i = 0; i < kCandidatePathCount; ++i) {
    PathMetrics path;
    path.id = "path-" + std::to_string(i);
    // Two delay groups plus a few outliers, so selection has to prefer the
    // closer RTT window instead of mixing fast and slow paths.
    if (i < 12) {
      path.rtt_ms = rng.Range(48, 72);
    } else if (i < 18) {
      path.rtt_ms = rng.Range(140, 190);
    } else {
      path.rtt_ms = rng.Range(280, 360);
    }
    path.loss_ratio = rng.Range(0, 25) / 100.0;
    path.jitter_ms = rng.Range(2, 25);
    path.bandwidth_kbps =
        rng.Range(kMinPathBandwidthKbps, kMaxPathBandwidthKbps);
    path.feedback_alive = true;
    snapshot.candidates.push_back(path);
  }

  snapshot.selection = SelectPaths(snapshot.candidates);
  std::vector<PathMetrics> active;
  for (const PathDecision& decision : snapshot.selection.selected) {
    active.push_back(decision.metrics);
  }

  // Make two selected paths unstable so the eviction step has work to do.
  if (active.size() >= 2) {
    active[0].jitter_ms = 90;
    active[1].feedback_alive = false;
  }
  StabilityResult stability = EvictUnstablePaths(active);
  snapshot.active = stability.kept;
  snapshot.evicted = stability.evicted;

  std::vector<PathMetrics> stable;
  for (const PathDecision& decision : snapshot.active) {
    stable.push_back(decision.metrics);
  }
  snapshot.quality = ChooseQuality(stable);

  // ---- Session paths: what survived the first eviction round carries the
  // media. The selected path with the lowest RTT acts as the direct path.
  std::vector<SimPath> paths;
  paths.reserve(snapshot.active.size());
  for (const PathDecision& decision : snapshot.active) {
    SimPath path;
    path.metrics = decision.metrics;
    paths.push_back(path);
  }
  int lowest_rtt = std::numeric_limits<int>::max();
  for (const SimPath& path : paths) {
    lowest_rtt = std::min(lowest_rtt, path.metrics.rtt_ms);
  }
  for (SimPath& path : paths) {
    if (path.metrics.rtt_ms == lowest_rtt) {
      path.is_direct = true;
      result.connect.direct_path_id = path.metrics.id;
      result.connect.direct_path_selected = true;
      break;
    }
  }

  // ---- Connect phase.
  const int64_t signaling_done = opts.signaling_delay_ms;
  int64_t first_path_ready = std::numeric_limits<int64_t>::max();
  int64_t all_paths_ready = 0;
  for (SimPath& path : paths) {
    // A path carries media once its probe made the round trip.
    path.ready_at_ms = signaling_done + path.metrics.rtt_ms;
    first_path_ready = std::min(first_path_ready, path.ready_at_ms);
    all_paths_ready = std::max(all_paths_ready, path.ready_at_ms);
  }
  int usable_kbps = 0;
  for (const SimPath& path : paths) {
    usable_kbps += std::max(0, path.metrics.bandwidth_kbps);
  }

  ConnectStats& connect = result.connect;
  connect.signaling_done_ms = signaling_done;
  connect.first_path_ready_ms = paths.empty() ? -1 : first_path_ready;
  connect.all_paths_ready_ms = all_paths_ready;
  connect.encoder_ready_ms = kEncoderInitMs;
  connect.active_paths = static_cast<int>(paths.size());

  // Encoder target that keeps the 4k transmitted peak, priced for the loss
  // this session runs with. At 1080p and 1440p the caps are encoder caps and
  // the fit is never applied.
  const int transmitted_peak_media_kbps =
      TransmittedPeakMediaKbps(kMax4kPeakBitrateKbps, opts.loss_ratio,
                               opts.fps);
  const QualityTarget initial =
      InitialTarget(usable_kbps, opts.loss_ratio, opts.fps,
                    opts.fixed_resolution, opts.bitrate_cap_kbps,
                    transmitted_peak_media_kbps);
  connect.resolution = ResolutionName(initial.resolution);
  connect.fps = initial.fps;
  connect.bitrate_kbps = initial.bitrate_kbps;

  const int64_t frame_interval = 1000 / opts.fps;
  const int64_t first_capture =
      paths.empty()
          ? -1
          : std::max(std::max(kEncoderInitMs, first_path_ready),
                     frame_interval);

  // One throughput bucket per full second of the session. Everything is
  // attributed to the second a frame was sent in: a completion metric that
  // stays under the configured fps and makes the rows comparable.
  const int second_count = static_cast<int>(opts.duration_ms / 1000);
  const int bucket_count = std::max(1, second_count);
  std::vector<SecondBucket> send_buckets(bucket_count);

  auto send_bucket_of = [&](int64_t t) {
    return std::min(static_cast<int>(std::max<int64_t>(0, t) / 1000),
                    bucket_count - 1);
  };

  // Send-window pacing of the encoder. At 4k the policy peak is a
  // transmitted one, so the encoder keeps every 1 s send window at its
  // target rate: the delta frames that share a keyframe's window give up
  // what the keyframe took, the way rate control repays an oversized frame
  // inside the window. Without it the keyframe second runs over the target
  // - measured, at t=2000 in the seed-7 run, at 1.25x when a PLI round adds
  // a second keyframe - and the transmitted peak overshoots with it. The
  // 1080p and 1440p caps are encoder caps; those steps are not paced.
  bool pace_transmitted_peak =
      initial.resolution == VideoResolution::k4k;
  std::vector<int64_t> window_budget_bytes(bucket_count, 0);
  std::vector<int64_t> window_media_bytes(bucket_count, 0);
  auto paced_frame_bytes = [&](int64_t t, int rate_kbps, bool keyframe) {
    const int64_t size = FrameBytes(rate_kbps, opts.fps, frame_interval,
                                    keyframe);
    if (!pace_transmitted_peak) {
      return size;
    }
    const int window = send_bucket_of(t);
    if (window_budget_bytes[window] == 0) {
      // One budget per window, frozen at the rate the window opened with: a
      // target move inside the window must not re-squeeze or re-expand the
      // frames already scheduled into it.
      window_budget_bytes[window] = static_cast<int64_t>(rate_kbps) * 125;
    }
    // Deltas make room for the next keyframe scheduled into the same window,
    // so the keyframe itself is not the frame that ends up squeezed.
    int64_t reserved = 0;
    if (!keyframe) {
      for (int64_t s = t + frame_interval; s < (t / 1000 + 1) * 1000;
           s += frame_interval) {
        if ((s - first_capture) % kKeyframeIntervalMs < frame_interval) {
          reserved = FrameBytes(rate_kbps, opts.fps, frame_interval, true);
          break;
        }
      }
    }
    const int64_t remaining = window_budget_bytes[window] -
                              window_media_bytes[window] - reserved;
    // A frame the window has no room for still goes out at its floor size:
    // the encoder pays for it out of the rest of the window, which keeps a
    // PLI-forced keyframe inside the window too.
    const int64_t paced =
        std::min(size, std::max<int64_t>(remaining, kPacketBytes));
    window_media_bytes[window] += paced;
    return paced;
  };

  int64_t t_last_frame = first_capture;
  // Last moment the session produced or completed a frame: the span the
  // averages are divided by. A short duration with a connect phase that
  // runs longer still gets honest averages.
  int64_t session_end_ms = opts.duration_ms;

  // Wire and packet counters of a frame go to the second it was sent in.
  auto account_wire = [&](SecondBucket& bucket, const FrameOutcome& outcome) {
    bucket.wire_bits += (outcome.media_bytes + outcome.parity_bytes +
                         outcome.retransmit_bytes) * 8.0;
    bucket.media_bits += outcome.media_bytes * 8.0;
    bucket.parity_bits += outcome.parity_bytes * 8.0;
    bucket.retransmit_bits += outcome.retransmit_bytes * 8.0;
    bucket.delivered_bits += outcome.delivered_bytes * 8.0;
    result.packets_sent += outcome.packets_sent;
    result.packets_lost += outcome.packets_lost;
    result.packets_recovered += outcome.packets_recovered;
    result.packets_retransmitted += outcome.retransmitted;
    result.media_bytes += outcome.media_bytes;
    result.parity_bytes += outcome.parity_bytes;
    result.retransmit_bytes += outcome.retransmit_bytes;
  };
  // Frame counters go to the second the frame was sent in.
  auto account_frame = [&](SecondBucket& send_bucket,
                           const FrameOutcome& outcome) {
    session_end_ms = std::max(session_end_ms, outcome.display_ms);
    if (outcome.displayed) {
      result.frames_displayed++;
      result.avg_frame_latency_ms += outcome.latency_ms;
      result.peak_frame_latency_ms =
          std::max(result.peak_frame_latency_ms, outcome.latency_ms);
      send_bucket.frames_displayed++;
      send_bucket.latency_sum_ms += outcome.latency_ms;
      send_bucket.latency_max_ms =
          std::max(send_bucket.latency_max_ms, outcome.latency_ms);
    } else {
      result.frames_dropped++;
      if (outcome.incomplete) {
        result.frames_dropped_incomplete++;
      } else {
        result.frames_dropped_stale++;
      }
      send_bucket.frames_dropped++;
    }
  };

  // Per second bookkeeping filled at the boundaries.
  std::vector<std::string> row_resolution(bucket_count);
  std::vector<int> row_target_kbps(bucket_count, 0);
  std::vector<int> row_active_paths(bucket_count, 0);
  std::vector<double> row_measured_loss(bucket_count, 0.0);
  int last_loss_row = -1;

  auto aggregate_wire_loss = [&]() {
    uint64_t sent = 0;
    uint64_t lost = 0;
    for (const SimPath& path : paths) {
      sent += path.sec_packets_sent;
      lost += path.sec_packets_lost;
    }
    return sent > 0 ? static_cast<double>(lost) / sent : 0.0;
  };

  connect.first_frame_capture_ms = first_capture;
  // Frames are scheduled by index, `first_capture + i * 1000 / fps`, so the
  // capture rate is the configured fps and not the rounded interval.
  int64_t frame_index = 0;
  ParityBudget budget;
  if (!paths.empty()) {
    // First frame: a keyframe at the connect bitrate. Nothing newer exists
    // yet, so the display cutoff does not apply to it. When loss takes the
    // keyframe down, the receiver asks for another one and the sender
    // captures again, the way a PLI loop works, until one gets through.
    constexpr int kMaxFirstFrameAttempts = 5;
    for (int attempt = 0; attempt < kMaxFirstFrameAttempts;
         ++attempt, ++frame_index) {
      const int64_t t = first_capture + frame_index * 1000 / opts.fps;
      const FrameOutcome outcome =
          SimulateFrame(t,
                        paced_frame_bytes(t, initial.bitrate_kbps, true),
                        DecodeMs(initial.resolution),
                        std::numeric_limits<int64_t>::max(), opts.loss_ratio,
                        &budget, &paths, &rng);
      connect.first_frame_attempts = attempt + 1;
      result.frames_captured++;
      result.parity_short_groups += outcome.parity_short;
      SecondBucket& send_bucket = send_buckets[send_bucket_of(t)];
      account_wire(send_bucket, outcome);
      account_frame(send_bucket, outcome);
      if (outcome.displayed) {
        connect.first_frame_display_ms = outcome.display_ms;
        connect.connect_to_first_frame_s = outcome.display_ms / 1000.0;
        connect.first_frame_path = outcome.last_path;
        // The next media frame follows this capture index.
        ++frame_index;
        break;
      }
    }
  }

  // ---- Media loop: one frame every interval until the duration is up.
  QualityControllerConfig controller_config;
  controller_config.fixed_resolution = opts.fixed_resolution;
  // The model paces its frames at `opts.fps`, so that is also the fps cap
  // the policy sees; see `InitialTarget` for what a lower decided fps means
  // here.
  controller_config.start_fps = opts.fps;
  QualityController controller(controller_config);
  VideoResolution current_resolution = initial.resolution;
  int media_kbps = initial.bitrate_kbps;
  int64_t next_quality_update = first_capture;

  auto apply_target = [&](const QualityTarget& target) {
    media_kbps = target.bitrate_kbps;
    if (opts.bitrate_cap_kbps > 0) {
      media_kbps = std::min(media_kbps, opts.bitrate_cap_kbps);
    }
    if (target.resolution == VideoResolution::k4k) {
      media_kbps = std::min(media_kbps, transmitted_peak_media_kbps);
    }
    current_resolution = target.resolution;
    pace_transmitted_peak = target.resolution == VideoResolution::k4k;
  };
  apply_target(initial);

  auto run_quality_update = [&](int64_t now) {
    int alive_kbps = 0;
    int alive = 0;
    for (const SimPath& path : paths) {
      if (path.up) {
        alive_kbps += std::max(0, path.metrics.bandwidth_kbps);
        ++alive;
      }
    }
    const int overhead =
        static_cast<int>(media_kbps *
                         ParityOverheadFraction(opts.loss_ratio, media_kbps,
                                                opts.fps));
    apply_target(controller.Update(alive_kbps, overhead, Timestamp::Millis(now)));
    for (size_t i = result.resolution_steps.size();
         i < controller.changes().size(); ++i) {
      const QualityChange& change = controller.changes()[i];
      result.resolution_steps.push_back({change.at.ms(),
                                         ResolutionName(change.from),
                                         ResolutionName(change.to)});
    }
    // The row of the second the update landed in follows the decision, so a
    // ramp inside one second shows up in its row.
    const int row = std::min(static_cast<int>(now / 1000), bucket_count - 1);
    row_resolution[row] = ResolutionName(current_resolution);
    row_target_kbps[row] = media_kbps;
    row_active_paths[row] = alive;
    return alive;
  };

  int boundary = 1;
  bool need_keyframe = false;
  for (;; ++frame_index) {
    const int64_t t = first_capture + frame_index * 1000 / opts.fps;
    if (paths.empty() || t >= opts.duration_ms) {
      break;
    }
    // Second boundary: evict on what was measured, then refresh quality.
    while (boundary < second_count && boundary * 1000 <= t) {
      row_measured_loss[boundary - 1] = aggregate_wire_loss();
      last_loss_row = boundary - 1;
      std::vector<PathMetrics> measured;
      for (SimPath& path : paths) {
        if (!path.up) {
          continue;
        }
        const double instant =
            path.sec_packets_sent > 0
                ? static_cast<double>(path.sec_packets_lost) /
                      path.sec_packets_sent
                : 0.0;
        // The stability check sees the smoothed loss: one second of packets
        // on one path is far too noisy to evict on, which is also why the
        // real controller feeds the policy a filtered measurement. Uniform
        // loss moves all paths together and evicts nobody; a path that
        // really diverges still crosses the margin.
        path.loss_ema =
            path.loss_ema < 0 ? instant : 0.7 * path.loss_ema + 0.3 * instant;
        PathMetrics metrics = path.metrics;
        metrics.loss_ratio = path.loss_ema;
        measured.push_back(metrics);
      }
      const StabilityResult round = EvictUnstablePaths(measured);
      for (const PathDecision& evicted : round.evicted) {
        for (SimPath& path : paths) {
          if (path.up && path.metrics.id == evicted.metrics.id) {
            path.up = false;
            result.evictions.push_back({boundary * 1000, path.metrics.id,
                                        evicted.reason});
          }
        }
      }
      for (SimPath& path : paths) {
        path.sec_packets_sent = 0;
        path.sec_packets_lost = 0;
      }
      run_quality_update(boundary * 1000);
      ++boundary;
    }

    // The quality controller is refreshed on its own cadence, which also
    // gives a higher step the dwell time it needs.
    while (next_quality_update + kQualityUpdateMs <= t) {
      next_quality_update += kQualityUpdateMs;
      run_quality_update(next_quality_update);
    }

    // A dropped frame breaks the delta chain: the next frame is a keyframe,
    // which is what a PLI round trip does to the stream.
    bool keyframe =
        ((t - first_capture) % kKeyframeIntervalMs) < frame_interval;
    if (need_keyframe) {
      keyframe = true;
      need_keyframe = false;
    }
    const FrameOutcome outcome =
        SimulateFrame(t, paced_frame_bytes(t, media_kbps, keyframe),
                      DecodeMs(current_resolution), kDisplayCutoffMs,
                      opts.loss_ratio, &budget, &paths, &rng);
    if (!outcome.displayed) {
      need_keyframe = true;
    }
    t_last_frame = t;
    result.frames_captured++;
    result.parity_short_groups += outcome.parity_short;
    SecondBucket& send_bucket = send_buckets[send_bucket_of(t)];
    account_wire(send_bucket, outcome);
    account_frame(send_bucket, outcome);
  }

  // Flush the loss row of the second the last frame ran in: the second
  // boundaries only cover the full seconds before it.
  if (!paths.empty() && second_count > 0) {
    const int partial =
        std::min(second_count - 1, static_cast<int>(t_last_frame / 1000));
    if (partial > last_loss_row) {
      row_measured_loss[partial] = aggregate_wire_loss();
    }
  }

  // ---- Per second rows and totals.
  if (bucket_count > 0) {
    if (row_resolution[0].empty()) {
      row_resolution[0] = connect.resolution;
    }
    row_active_paths[0] = connect.active_paths;
    row_target_kbps[0] = connect.bitrate_kbps;
    for (int s = 1; s < bucket_count; ++s) {
      if (row_resolution[s].empty()) {
        row_resolution[s] = row_resolution[s - 1];
        row_target_kbps[s] = row_target_kbps[s - 1];
        row_active_paths[s] = row_active_paths[s - 1];
      }
    }
  }

  result.throughput.reserve(second_count);
  // Averages come from the raw totals over the span the session actually
  // ran, so a partial trailing second or an overshooting connect phase
  // cannot skew them; peaks only from full seconds.
  const double duration_s = std::max<int64_t>(1, session_end_ms) / 1000.0;
  const bool last_row_partial = opts.duration_ms % 1000 != 0;
  for (int s = 0; s < second_count; ++s) {
    const SecondBucket& bucket = send_buckets[s];
    ThroughputSample sample;
    sample.time_ms = s * 1000;
    sample.resolution = row_resolution[s];
    sample.encoder_target_kbps = row_target_kbps[s];
    sample.media_kbps = static_cast<int>(bucket.media_bits / 1000.0);
    sample.parity_kbps = static_cast<int>(bucket.parity_bits / 1000.0);
    sample.retransmission_kbps =
        static_cast<int>(bucket.retransmit_bits / 1000.0);
    sample.wire_kbps = static_cast<int>(bucket.wire_bits / 1000.0);
    sample.delivered_kbps = static_cast<int>(bucket.delivered_bits / 1000.0);
    sample.active_paths = row_active_paths[s];
    sample.display_fps = bucket.frames_displayed;
    sample.frames_dropped = bucket.frames_dropped;
    sample.measured_loss = row_measured_loss[s];
    sample.avg_frame_latency_ms =
        bucket.frames_displayed > 0
            ? bucket.latency_sum_ms / bucket.frames_displayed
            : 0.0;
    result.throughput.push_back(sample);

    const bool count_for_peak = !(last_row_partial && s == second_count - 1);
    if (count_for_peak) {
      result.peak_wire_kbps =
          std::max(result.peak_wire_kbps, static_cast<double>(sample.wire_kbps));
      result.peak_media_kbps =
          std::max(result.peak_media_kbps,
                   static_cast<double>(sample.media_kbps));
    }
  }
  result.avg_wire_kbps = (result.media_bytes + result.parity_bytes +
                          result.retransmit_bytes) * 8.0 / 1000.0 / duration_s;
  result.avg_media_kbps = result.media_bytes * 8.0 / 1000.0 / duration_s;
  result.avg_display_fps = result.frames_displayed / duration_s;
  if (result.frames_displayed > 0) {
    result.avg_frame_latency_ms /= result.frames_displayed;
  }

  // ---- Per path totals.
  const double session_s = duration_s;
  for (const SimPath& path : paths) {
    PathThroughput row;
    row.id = path.metrics.id;
    row.is_direct = path.is_direct;
    row.rtt_ms = path.metrics.rtt_ms;
    row.bandwidth_kbps = path.metrics.bandwidth_kbps;
    const uint64_t total_bytes =
        path.media_bytes + path.parity_bytes + path.retransmit_bytes;
    row.avg_wire_kbps = total_bytes * 8.0 / 1000.0 / session_s;
    row.measured_loss =
        path.total_packets_sent > 0
            ? static_cast<double>(path.total_packets_lost) /
                  path.total_packets_sent
            : 0.0;
    row.packets_sent = path.total_packets_sent;
    row.packets_lost = path.total_packets_lost;
    result.paths.push_back(row);
  }

  return result;
}

std::optional<VideoResolution> ParseResolution(const std::string& text) {
  std::string lower;
  lower.reserve(text.size());
  for (char c : text) {
    lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (lower == "720p" || lower == "1280x720") {
    return VideoResolution::k720p;
  }
  if (lower == "1080p" || lower == "1920x1080") {
    return VideoResolution::k1080p;
  }
  if (lower == "1440p" || lower == "2560x1440") {
    return VideoResolution::k1440p;
  }
  if (lower == "4k" || lower == "2160p" || lower == "3840x2160") {
    return VideoResolution::k4k;
  }
  return std::nullopt;
}

std::string PipelineSnapshotJson(const PipelineSnapshot& snapshot) {
  std::ostringstream out;
  out << "{\n";
  out << "  \"candidate_count\": " << snapshot.candidates.size() << ",\n";
  out << "  \"selected_count\": " << snapshot.selection.selected.size()
      << ",\n";
  out << "  \"rtt_span_ms\": " << snapshot.selection.rtt_span_ms << ",\n";
  out << "  \"active_count\": " << snapshot.active.size() << ",\n";
  out << "  \"evicted_count\": " << snapshot.evicted.size() << ",\n";
  out << "  \"resolution\": \"" << ResolutionName(snapshot.quality.resolution)
      << "\",\n";
  out << "  \"fps\": " << snapshot.quality.fps << ",\n";
  out << "  \"bitrate_kbps\": " << snapshot.quality.bitrate_kbps << ",\n";
  out << "  \"usable_bandwidth_kbps\": "
      << snapshot.quality.usable_bandwidth_kbps << ",\n";
  out << "  \"selected\": [";
  for (size_t i = 0; i < snapshot.selection.selected.size(); ++i) {
    const PathMetrics& path = snapshot.selection.selected[i].metrics;
    if (i > 0) {
      out << ", ";
    }
    out << "{\"id\": \"" << path.id << "\", \"rtt_ms\": " << path.rtt_ms
        << ", \"loss_ratio\": " << path.loss_ratio
        << ", \"bandwidth_kbps\": " << path.bandwidth_kbps << "}";
  }
  out << "]\n}\n";
  return out.str();
}

std::string SimulatedPipelineResultJson(const SimulatedPipelineResult& result) {
  std::ostringstream out;
  out << "{\n";
  out << "  \"options\": {\n";
  out << "    \"seed\": " << result.options.seed << ",\n";
  out << "    \"loss_ratio\": " << result.options.loss_ratio << ",\n";
  out << "    \"resolution\": \""
      << (result.options.fixed_resolution
              ? ResolutionName(*result.options.fixed_resolution)
              : "auto")
      << "\",\n";
  out << "    \"bitrate_cap_kbps\": " << result.options.bitrate_cap_kbps
      << ",\n";
  out << "    \"duration_ms\": " << result.options.duration_ms << ",\n";
  out << "    \"fps\": " << result.options.fps << "\n";
  out << "  },\n";

  out << "  \"selection\": {\n";
  out << "    \"candidate_count\": " << result.snapshot.candidates.size()
      << ",\n";
  out << "    \"selected_count\": " << result.snapshot.selection.selected.size()
      << ",\n";
  out << "    \"rtt_span_ms\": " << result.snapshot.selection.rtt_span_ms
      << ",\n";
  out << "    \"active_count\": " << result.snapshot.active.size() << ",\n";
  out << "    \"evicted_count\": " << result.snapshot.evicted.size() << "\n";
  out << "  },\n";

  const ConnectStats& connect = result.connect;
  out << "  \"connect\": {\n";
  out << "    \"signaling_done_ms\": " << connect.signaling_done_ms << ",\n";
  out << "    \"first_path_ready_ms\": " << connect.first_path_ready_ms
      << ",\n";
  out << "    \"all_paths_ready_ms\": " << connect.all_paths_ready_ms << ",\n";
  out << "    \"encoder_ready_ms\": " << connect.encoder_ready_ms << ",\n";
  out << "    \"first_frame_capture_ms\": " << connect.first_frame_capture_ms
      << ",\n";
  out << "    \"first_frame_display_ms\": " << connect.first_frame_display_ms
      << ",\n";
  out << "    \"connect_to_first_frame_s\": "
      << connect.connect_to_first_frame_s << ",\n";
  out << "    \"first_frame_attempts\": " << connect.first_frame_attempts
      << ",\n";
  out << "    \"first_frame_path\": \"" << connect.first_frame_path
      << "\",\n";
  out << "    \"direct_path_id\": \"" << connect.direct_path_id << "\",\n";
  out << "    \"resolution\": \"" << connect.resolution << "\",\n";
  out << "    \"fps\": " << connect.fps << ",\n";
  out << "    \"bitrate_kbps\": " << connect.bitrate_kbps << ",\n";
  out << "    \"active_paths\": " << connect.active_paths << "\n";
  out << "  },\n";

  out << "  \"totals\": {\n";
  out << "    \"avg_wire_kbps\": " << result.avg_wire_kbps << ",\n";
  out << "    \"peak_wire_kbps\": " << result.peak_wire_kbps << ",\n";
  out << "    \"avg_media_kbps\": " << result.avg_media_kbps << ",\n";
  out << "    \"peak_media_kbps\": " << result.peak_media_kbps << ",\n";
  out << "    \"avg_display_fps\": " << result.avg_display_fps << ",\n";
  out << "    \"frames_captured\": " << result.frames_captured << ",\n";
  out << "    \"frames_displayed\": " << result.frames_displayed << ",\n";
  out << "    \"frames_dropped\": " << result.frames_dropped << ",\n";
  out << "    \"frames_dropped_stale\": " << result.frames_dropped_stale
      << ",\n";
  out << "    \"frames_dropped_incomplete\": "
      << result.frames_dropped_incomplete << ",\n";
  out << "    \"packets_sent\": " << result.packets_sent << ",\n";
  out << "    \"packets_lost\": " << result.packets_lost << ",\n";
  out << "    \"packets_recovered\": " << result.packets_recovered << ",\n";
  out << "    \"packets_retransmitted\": " << result.packets_retransmitted
      << ",\n";
  out << "    \"parity_short_groups\": " << result.parity_short_groups
      << ",\n";
  out << "    \"avg_frame_latency_ms\": " << result.avg_frame_latency_ms
      << ",\n";
  out << "    \"peak_frame_latency_ms\": " << result.peak_frame_latency_ms
      << "\n";
  out << "  },\n";

  out << "  \"throughput\": [\n";
  for (size_t i = 0; i < result.throughput.size(); ++i) {
    const ThroughputSample& s = result.throughput[i];
    out << "    {\"time_ms\": " << s.time_ms << ", \"resolution\": \""
        << s.resolution << "\", \"encoder_target_kbps\": "
        << s.encoder_target_kbps << ", \"media_kbps\": " << s.media_kbps
        << ", \"parity_kbps\": " << s.parity_kbps
        << ", \"retransmission_kbps\": " << s.retransmission_kbps
        << ", \"wire_kbps\": " << s.wire_kbps
        << ", \"delivered_kbps\": " << s.delivered_kbps
        << ", \"active_paths\": " << s.active_paths
        << ", \"display_fps\": " << s.display_fps
        << ", \"frames_dropped\": " << s.frames_dropped
        << ", \"measured_loss\": " << s.measured_loss
        << ", \"avg_frame_latency_ms\": " << s.avg_frame_latency_ms << "}"
        << (i + 1 < result.throughput.size() ? "," : "") << "\n";
  }
  out << "  ],\n";

  out << "  \"paths\": [\n";
  for (size_t i = 0; i < result.paths.size(); ++i) {
    const PathThroughput& p = result.paths[i];
    out << "    {\"id\": \"" << p.id << "\", \"is_direct\": "
        << (p.is_direct ? "true" : "false") << ", \"rtt_ms\": " << p.rtt_ms
        << ", \"bandwidth_kbps\": " << p.bandwidth_kbps
        << ", \"avg_wire_kbps\": " << p.avg_wire_kbps
        << ", \"measured_loss\": " << p.measured_loss
        << ", \"packets_sent\": " << p.packets_sent
        << ", \"packets_lost\": " << p.packets_lost << "}"
        << (i + 1 < result.paths.size() ? "," : "") << "\n";
  }
  out << "  ],\n";

  out << "  \"evictions\": [\n";
  for (size_t i = 0; i < result.evictions.size(); ++i) {
    const SessionEviction& e = result.evictions[i];
    out << "    {\"at_ms\": " << e.at_ms << ", \"path_id\": \"" << e.path_id
        << "\", \"reason\": \"" << e.reason << "\"}"
        << (i + 1 < result.evictions.size() ? "," : "") << "\n";
  }
  out << "  ],\n";

  out << "  \"resolution_steps\": [\n";
  for (size_t i = 0; i < result.resolution_steps.size(); ++i) {
    const ResolutionStep& step = result.resolution_steps[i];
    out << "    {\"at_ms\": " << step.at_ms << ", \"from\": \"" << step.from
        << "\", \"to\": \"" << step.to << "\"}"
        << (i + 1 < result.resolution_steps.size() ? "," : "") << "\n";
  }
  out << "  ]\n";
  out << "}\n";
  return out.str();
}

std::string PipelineResultSummaryText(const SimulatedPipelineResult& result) {
  std::ostringstream out;
  const SimulatedPipelineOptions& opts = result.options;
  out << "simulated multipath pipeline\n";
  out << "seed " << opts.seed << " | loss " << opts.loss_ratio * 100.0
      << "% | resolution "
      << (opts.fixed_resolution ? ResolutionName(*opts.fixed_resolution)
                                : "auto")
      << " | bitrate cap "
      << (opts.bitrate_cap_kbps > 0
              ? std::to_string(opts.bitrate_cap_kbps) + " kbps"
              : "none")
      << " | duration " << opts.duration_ms / 1000.0 << " s | fps "
      << opts.fps << "\n";

  out << "paths: " << result.snapshot.candidates.size() << " candidates -> "
      << result.snapshot.selection.selected.size() << " selected -> "
      << result.snapshot.active.size() << " active (rtt span "
      << result.snapshot.selection.rtt_span_ms << " ms)\n";

  const ConnectStats& connect = result.connect;
  if (connect.first_frame_display_ms >= 0) {
    out << "connect: first frame at " << connect.connect_to_first_frame_s
        << " s (signaling " << connect.signaling_done_ms << " ms, first path "
        << connect.first_path_ready_ms << " ms, all paths "
        << connect.all_paths_ready_ms << " ms"
        << (connect.first_frame_attempts > 1
                ? ", " + std::to_string(connect.first_frame_attempts) +
                      " keyframes"
                : "")
        << ", via " << connect.first_frame_path << ", " << connect.resolution
        << " @ " << connect.bitrate_kbps << " kbps)\n";
    if (connect.fps != opts.fps) {
      out << "quality: fps ladder decided " << connect.fps
          << " fps at the start budget (model paces at " << opts.fps
          << ")\n";
    }
  } else {
    out << "connect: FAILED, no frame displayed\n";
  }

  out << "throughput: wire avg " << result.avg_wire_kbps << " peak "
      << result.peak_wire_kbps << " kbps | media avg " << result.avg_media_kbps
      << " peak " << result.peak_media_kbps << " kbps\n";
  out << "display: " << result.avg_display_fps << " fps avg | latency avg "
      << result.avg_frame_latency_ms << " ms peak "
      << result.peak_frame_latency_ms << " ms | frames "
      << result.frames_captured << " captured, " << result.frames_displayed
      << " displayed, " << result.frames_dropped << " dropped ("
      << result.frames_dropped_stale << " stale, "
      << result.frames_dropped_incomplete << " incomplete)\n";
  const double loss_percent =
      result.packets_sent > 0
          ? 100.0 * result.packets_lost / result.packets_sent
          : 0.0;
  out << "wire: " << result.packets_sent << " packets, " << result.packets_lost
      << " lost (" << loss_percent << "%), " << result.packets_recovered
      << " recovered by parity, " << result.packets_retransmitted
      << " retransmitted";
  if (result.parity_short_groups > 0) {
    out << ", " << result.parity_short_groups << " groups short on parity";
  }
  out << "\n";

  if (!result.resolution_steps.empty()) {
    out << "resolution steps:";
    for (const ResolutionStep& step : result.resolution_steps) {
      out << " " << step.at_ms / 1000.0 << "s " << step.from << "->"
          << step.to;
    }
    out << "\n";
  }
  if (!result.evictions.empty()) {
    out << "evictions during session:";
    for (const SessionEviction& eviction : result.evictions) {
      out << " " << eviction.at_ms / 1000.0 << "s " << eviction.path_id << " ("
          << eviction.reason << ")";
    }
    out << "\n";
  }
  return out.str();
}

}  // namespace multipath
}  // namespace webrtc
