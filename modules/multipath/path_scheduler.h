/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_SCHEDULER_H_
#define MODULES_MULTIPATH_PATH_SCHEDULER_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "api/call/transport.h"
#include "api/units/timestamp.h"
#include "modules/multipath/multipath_protocol.h"
#include "rtc_base/buffer.h"
#include "rtc_base/containers/flat_map.h"

namespace webrtc {
namespace multipath {

// Traffic classes served by `PathScheduler`.
enum class ScheduledClass : uint8_t {
  kControl = 0,         // RTCP and control input: sent at once, never shaped.
  kMedia = 1,           // New video.
  kParity = 2,          // Erasure code parity, kept in step with its media.
  kRetransmission = 3,  // RTX.
  kPadding = 4,         // Bandwidth probes.
};

// Send state of one path as decided by `PathController`.
struct SchedulerPath {
  std::string id;
  // Rate this path is shaped to on the wire, 0 for an idle path. A send
  // quota of a leased path is already clamped into it by the controller.
  int rate_kbps = 0;
  // Emit probe packets to fill the path up to `rate_kbps`.
  bool padding = false;
  // The path's lease quota binds at or below its capacity estimate: the
  // stale frame valve counts the packets it drops while every rate
  // bearing path is in this state as quota drops.
  bool quota_bound = false;
  // Control packets go to the lowest RTT paths first.
  int rtt_ms = 0;
  double loss_ratio = 0.0;
};

struct SchedulerPathStats {
  std::string id;
  uint64_t media_bytes = 0;
  uint64_t parity_bytes = 0;
  uint64_t rtx_bytes = 0;
  uint64_t padding_bytes = 0;
  uint64_t control_bytes = 0;
  uint64_t media_packets = 0;
  uint64_t parity_packets = 0;
  uint64_t padding_packets = 0;
  int rate_kbps = 0;
  // Wire bytes that left while the path's token bucket was in debt: the
  // burst a full bucket is allowed to take. Expected to be a few packets
  // per second window; it is the number the "over-sent" acceptance reads.
  uint64_t quota_overage_bytes = 0;
};

struct SchedulerStats {
  uint64_t media_packets = 0;
  uint64_t parity_packets = 0;
  uint64_t rtx_packets = 0;
  uint64_t media_bytes = 0;
  uint64_t parity_bytes = 0;
  uint64_t rtx_bytes = 0;
  uint64_t padding_bytes = 0;
  uint64_t control_packets = 0;
  uint64_t control_bytes = 0;
  uint64_t groups_coded = 0;
  uint64_t stale_frames_dropped = 0;
  uint64_t stale_packets_dropped = 0;
  // Of `stale_packets_dropped`, the ones the valve dropped while every
  // rate bearing path was quota bound: the honest "your quota starved me"
  // signal for the control plane. A quota never drops a packet by itself -
  // it clamps the shaping rate, and the valve sheds what can no longer be
  // sent in time.
  uint64_t quota_dropped_packets = 0;
  uint64_t quota_overage_bytes = 0;
  // Groups that got fewer parity packets than the loss rate asks for.
  uint64_t parity_short_groups = 0;
  uint64_t send_failures = 0;
  // Time the queued packets need at the current path rates.
  int64_t queue_time_ms = 0;
  size_t queued_packets = 0;
};

// Sender side data plane of the multipath transport.
//
// `PathScheduler` is the pacer of the bundle: the Call hands it every RTP and
// RTCP packet and the scheduler decides on which path and when each one
// leaves. It
//  * stripes packets over the active paths with per-path token buckets, so
//    the load follows each path's rate estimate and no path is overdriven,
//  * sends control traffic first, on the lowest RTT paths, with redundancy,
//  * protects each frame with Reed-Solomon parity sized from the measured
//    loss, so most losses are repaired without a round trip,
//  * drops frames that can no longer reach the screen in time instead of
//    letting them hold newer frames (or stale retransmissions) back.
//
// All methods run on the transport queue.
class PathScheduler {
 public:
  struct Config {
    int media_payload_type = -1;
    int rtx_payload_type = -1;
    uint32_t media_ssrc = 0;
    // Copies of redundant control traffic (RTCP, control input).
    int control_redundancy = 2;
    // A frame older than this is dropped from the queue: the receive side
    // gives up on frames that are later than this, so sending them would
    // only delay the frames behind them.
    int frame_max_age_ms = 150;
    // Queue aging starts this long after the first media packet went
    // out; before that the set is still connecting and the queued key
    // frames are the ones the display waits for (see `IsStale`).
    int aging_grace_ms = 400;
    // Retransmissions get a few round trips before they count as stale:
    // a retransmission of an older frame is what restores the continuity
    // the decoder needs, and the receiver keeps asking for a packet for
    // `rtp_history_ms`, so dropping it early only widens the hole.
    int rtx_max_age_ms = 600;
    // Credit a path may bank, in time at its rate and as a byte floor.
    int bucket_ms = 10;
    int bucket_min_bytes = 2600;
    int padding_packet_bytes = 1000;
    int padding_interval_ms = 4;
    // Parity is sized so that a group is lost with at most this probability.
    double erasure_failure_target = 1e-4;
    // Largest media group; k + m has to stay below 256.
    int erasure_max_media = 170;
    // Parity allowance: a share of the media bytes plus a floor rate, so
    // small frames (which need many parity packets each) stay affordable.
    double parity_share_of_media = 0.82;  // 45% of media + parity.
    int parity_floor_kbps = 3000;
    // The burst has to fund the parity of a whole protection group at the
    // highest loss the erasure code sizes for: a keyframe that arrives
    // under-protected loses its dependency descriptor structure, and the
    // decoder stays dark until the next keyframe that makes it through.
    int parity_burst_bytes = 260000;
  };

  struct Callbacks {
    // Hands one framed packet to a path. Returns false if the path is down.
    std::function<bool(const std::string& path_id,
                       PathFrameType type,
                       std::span<const uint8_t> payload)>
        send;
    // Called when an RTP packet leaves on a path; feeds Call::OnSentPacket.
    std::function<void(const PacketOptions& options, size_t size)> on_rtp_sent;
  };

  PathScheduler(Config config, Callbacks callbacks);
  ~PathScheduler();

  // webrtc::Transport entry points.
  void EnqueueRtp(std::span<const uint8_t> packet,
                  const PacketOptions& options,
                  Timestamp now);
  void EnqueueRtcp(std::span<const uint8_t> packet, Timestamp now);

  // Control message for one specific path (handshake, ping, report, echo).
  // Sent at once, not shaped.
  bool SendOnPath(const std::string& path_id,
                  PathFrameType type,
                  std::span<const uint8_t> payload);
  // Control message that must survive single path loss (RTCP, control
  // input): one copy on each of the best `control_redundancy` paths.
  size_t SendRedundant(PathFrameType type, std::span<const uint8_t> payload);

  // Control ranking: lowest RTT first, then lowest loss.
  std::vector<std::string> RankedControlPaths(size_t count) const;

  // Paths and rates from the controller. Paths missing from `paths` are
  // forgotten; a path with rate 0 carries control traffic only.
  void SetPaths(const std::vector<SchedulerPath>& paths);
  // Packet loss the parity is sized for.
  void SetErasureLoss(double loss_ratio);
  // Hard cap for media + parity + RTX + probe bits on the wire, 0 = none.
  // Control traffic stays exempt so feedback and input never stall.
  void SetMediaRateCapKbps(int cap_kbps);

  // Sends whatever the path credit allows. Returns when `Pump` has to run
  // again, or infinity when nothing is pending.
  Timestamp Pump(Timestamp now);

  SchedulerStats stats() const;
  std::vector<SchedulerPathStats> PathStats() const;
  int TotalRateKbps() const;
  int media_rate_cap_kbps() const { return media_rate_cap_kbps_; }

 private:
  static constexpr uint32_t kNoFrame = 0xFFFFFFFF;

  struct QueuedPacket {
    QueuedPacket(BufferT<uint8_t> packet,
                 ScheduledClass packet_class,
                 const PacketOptions& packet_options,
                 uint32_t packet_frame,
                 bool packet_is_rtp)
        : data(std::move(packet)),
        clazz(packet_class),
        options(packet_options),
        frame(packet_frame),
        is_rtp(packet_is_rtp) {}
    BufferT<uint8_t> data;
    ScheduledClass clazz;
    PacketOptions options;
    uint32_t frame;  // RTP timestamp, kNoFrame when not RTP.
    bool is_rtp;
  };

  struct PathSlot {
    SchedulerPath config;
    SchedulerPathStats stats;
    double credits = 0.0;  // Bytes this path may send right now.
    double bucket = 0.0;
    int64_t last_refill_ms = 0;
    int64_t down_until_ms = 0;  // Send failed: retry media after this time.
    // When this path last carried a media or parity packet. A path that
    // has not carried any for a while is probing an idle link, and its
    // probe padding may drain the whole bucket: the half bucket the
    // padding stops at otherwise reserves room for media, of which an
    // idle path has none - and a connect probe of a fresh path would
    // never get its step out inside the step duration.
    int64_t last_media_ms = -1;
  };

  struct Group {
    uint32_t ssrc = 0;
    uint32_t timestamp = 0;
    uint16_t first_seq = 0;
    uint16_t expected_next_seq = 0;
    std::vector<Buffer> media;
    size_t last_packet_length = 0;
  };

  void Refill(Timestamp now);
  PathSlot* FindSlot(const std::string& path_id);
  // Index of the path that should carry a `bytes` packet next, or -1 when
  // no path has credit for it.
  int PickSlot(size_t bytes, int64_t now_ms);
  // True when every path that could carry a packet right now is quota
  // bound: whatever the valve drops in this state is dropped because the
  // quotas starved the drain, not because the link was slow.
  bool QuotaStarvedNow() const;
  // Drops leading packets of frames that are too old to be useful.
  void DropStaleHead(Timestamp now);
  bool IsStale(const QueuedPacket& packet, Timestamp now) const;
  bool Emit(PathSlot& slot, QueuedPacket& packet, Timestamp now);
  bool EmitPadding(PathSlot& slot, size_t bytes);
  void AddMediaPacket(uint32_t ssrc,
                      uint16_t seq,
                      uint32_t timestamp,
                      bool marker,
                      std::span<const uint8_t> packet,
                      Timestamp now);
  void CloseGroup(bool last_of_frame, Timestamp now);
  int ParityFor(int media_count);

  const Config config_;
  const Callbacks callbacks_;

  std::vector<PathSlot> slots_;
  std::deque<QueuedPacket> queue_;
  int round_robin_ = 0;

  // Frame age tracking: first time the scheduler saw each RTP timestamp.
  flat_map<uint32_t, int64_t> frame_first_seen_ms_;
  std::deque<uint32_t> frame_order_;

  // Erasure coding.
  std::optional<Group> group_;
  double erasure_loss_ = 0.02;
  std::vector<int> parity_cache_;  // Indexed by media count - 1, -1 = unknown.
  double parity_tokens_ = 0.0;
  int64_t parity_last_refill_ms_ = 0;

  // Optional aggregate cap for everything except control traffic.
  int media_rate_cap_kbps_ = 0;
  double media_cap_credits_ = 0.0;
  int64_t media_cap_last_refill_ms_ = 0;

  SchedulerStats stats_;

  // Set once the first media packet has gone out. While it is false - and
  // for a grace stretch after it - the set is still connecting and queued
  // frames do not age off (see `IsStale`).
  bool has_sent_media_ = false;
  int64_t first_media_ms_ = -1;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_SCHEDULER_H_
