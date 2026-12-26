/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_REASSEMBLER_H_
#define MODULES_MULTIPATH_PATH_REASSEMBLER_H_

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "api/units/timestamp.h"
#include "rtc_base/buffer.h"

namespace webrtc {
namespace multipath {

// Age an outcome keeps counting for the receive health share. Long enough
// to hold a few dozen frames at the 30 fps the thresholds are calibrated
// for, short enough that a dead picture drains the window and the share
// falls instead of resting on old good frames.
inline constexpr int kReceiveHealthWindowMs = 2000;

// Derived, windowed frame health of the released frames. Cumulative
// counters say how the stream went since it started; this says how it is
// going now, which is what an adaptation decision can act on.
struct ReceiveHealthStats {
  // Share of the frames released inside the window that came out with
  // every media packet (parity repair included), in [0, 1]. 1 when the
  // window holds no frames: no evidence is never evidence of sickness.
  double health_share = 1.0;
  // Frames the share was computed over, and how many of them were
  // released with a gap.
  uint32_t window_frames = 0;
  uint32_t window_incomplete = 0;
  // Consecutive frames at the tail of the stream that were released with
  // a gap. A long run means the receiver is not keeping up with the loss
  // even with parity and RTX.
  uint32_t incomplete_run = 0;
  // Release time of the window's frames minus the frame's wire RTP
  // timestamp (90 kHz, so ms): the transport delay of a frame, offset by
  // the constant between the wire stamps and the clock. `delay_min_ms` is
  // the smallest in the window, so `delay_max_ms - delay_min_ms` is the
  // spread: a stream whose frames are all equally late is a delayed
  // stream, a stream whose frames fall behind the floor of the window is
  // queueing up, and queueing is what turns into frames the receiver has
  // to drop before decoding.
  int64_t delay_max_ms = -1;
  int64_t delay_min_ms = -1;
  int64_t delay_avg_ms = -1;
};

struct ReassemblerConfig {
  // Upper bound on how long a damaged frame is held for stragglers and
  // parity before it is released with a gap (RTX then takes over).
  int frame_hold_ms = 150;
  // Quiet time after the last arrival of a group before a gap counts as a
  // loss and is repaired or given up. Has to exceed the delay spread
  // between the active paths, which the RTT similarity of the selected set
  // keeps small.
  int straggler_grace_ms = 10;
  // Dead gap watchdog: a gap released to the RTP stack that RTX has not
  // filled within this long never fills - the packet is gone and every
  // frame behind it is undecodable until the next key frame. The session
  // keeps this at twice the smallest active round trip plus a margin (see
  // `MultipathSession::ApplyControllerOutput`); when a gap outlives it the
  // reassembler fires `dead_gap_callback` once per gap. Without the
  // watchdog a single unrepaired hole parks the receiver for the WebRTC
  // 3 s no-decodable-frame timeout (measured: one 3.2 s stall, 90 frames
  // dropped in the frame buffer at once).
  int dead_gap_timeout_ms = 1000;
};

struct ReassemblerStats {
  uint64_t frames_released = 0;
  uint64_t frames_complete = 0;   // Released with every media packet.
  uint64_t frames_repaired = 0;   // Completed with erasure coded parity.
  uint64_t frames_incomplete = 0;  // Released with a gap for RTX to repair.
  uint64_t packets_recovered = 0;
  uint64_t media_packets = 0;
  uint64_t duplicate_packets = 0;
  // Media packets of frames that were already released, passed through to
  // the RTP stack for it to dedupe (stragglers of released gap frames).
  uint64_t stragglers_passed = 0;
  uint64_t parity_packets = 0;
  uint64_t parity_bytes = 0;
  uint64_t group_decodes = 0;
  uint64_t group_decode_failures = 0;
  int64_t total_hold_ms = 0;
  int64_t max_hold_ms = 0;
  size_t pending_packets = 0;
  // Released gaps the watchdog gave up on (one fire per gap; a gap that
  // fills later - a very late RTX - still shows as a dead gap fire).
  uint64_t dead_gaps = 0;
  size_t open_gaps = 0;
};

// Receiver side data plane of the multipath transport.
//
// Packets of one frame arrive on different paths with different delays and
// some of them are lost. `PathReassembler` merges the arrivals, rebuilds lost
// media packets from the Reed-Solomon parity that `PathScheduler` sent with
// the frame, and hands complete frames to the RTP stack in sequence order.
//
// A frame is released as soon as it is complete, which costs no extra delay
// over a lossless single path. Only a damaged frame waits, and never longer
// than `frame_hold_ms`; it is then released with the gap so the standard
// NACK/RTX path of the receiver can finish it.
//
// All methods run on the transport queue.
class PathReassembler {
 public:
  // Hands an RTP packet to the RTP stack with its real arrival time.
  using DeliverRtp = std::function<void(std::span<const uint8_t> rtp,
                                        Timestamp arrival,
                                        bool recovered)>;

  PathReassembler(ReassemblerConfig config, DeliverRtp deliver);
  ~PathReassembler();

  // Original media packet of the protected stream.
  void OnMediaPacket(std::span<const uint8_t> rtp, Timestamp arrival);
  // True when a retransmission of this sequence number is still worth
  // handing to the RTP stack: either the frame it belongs to has not been
  // released yet, or the frame was released with this sequence missing (a
  // gap, which the receiver is waiting for RTX to fill). A retransmission
  // of a packet the receiver already got is a duplicate, and the
  // receiver's dependency descriptor unwrapper - which cannot go
  // backwards - would corrupt the frame ids of everything after it.
  bool RtxStillNeeded(uint16_t sequence_number) const;
  // The RTX path delivered a retransmission of `sequence_number` that was
  // needed: a released gap it fills is closed, and the watchdog stops
  // counting it towards a key frame rescue.
  void OnRtxFilled(uint16_t sequence_number);
  // RTX (and any other RTP): passed through at once.
  void OnOtherRtp(std::span<const uint8_t> rtp, Timestamp arrival);
  // Payload of a kParity frame.
  void OnParity(std::span<const uint8_t> payload, Timestamp arrival);

  // Quiet time before a missing packet counts as lost, so that the delay
  // spread of the active path set is waited out instead of being repaired
  // as if it were loss. The session follows the controller's selection.
  void set_straggler_grace_ms(int ms) { straggler_grace_ms_ = ms; }
  // Dead gap watchdog (see `ReassemblerConfig::dead_gap_timeout_ms`). The
  // session follows the round trip times of the active set. The callback
  // fires on the session queue, in the middle of the datagram handling
  // that ran the pump - it has to be cheap and non-reentrant (the session
  // rate limits what it does with it).
  void set_dead_gap_timeout_ms(int ms) { dead_gap_timeout_ms_ = ms; }
  void set_dead_gap_callback(
      std::function<void(uint32_t sequence, Timestamp now)> callback) {
    dead_gap_callback_ = std::move(callback);
  }

  // Runs deadline handling. Returns the next deadline or infinity.
  Timestamp Pump(Timestamp now);

  ReassemblerStats stats() const;

  // Frame health over the last `kReceiveHealthWindowMs` of releases, and
  // the trailing run of incomplete frames. Slides the window forward to
  // `now`, so it reads honestly even when releases have stopped.
  ReceiveHealthStats Health(Timestamp now);

 private:
  static constexpr uint32_t kNoPacket = 0xFFFFFFFF;

  struct PendingPacket {
    Buffer data;
    Timestamp arrival = Timestamp::MinusInfinity();
    uint32_t timestamp = 0;
    bool marker = false;
    bool recovered = false;
  };

  struct Group {
    uint32_t timestamp = 0;
    uint32_t first_seq = 0;
    int media_total = 0;
    int parity_total = 0;
    size_t symbol_length = 0;
    size_t last_packet_length = 0;
    bool last_of_frame = false;
    std::vector<Buffer> parity;  // Indexed by parity index, empty = lost.
    int parity_count = 0;
    Timestamp first_arrival = Timestamp::MinusInfinity();
    Timestamp last_arrival = Timestamp::MinusInfinity();
    bool complete = false;  // Every media packet is available.
    bool given_up = false;  // Not repairable with the parity that arrived.
  };

  uint32_t Unwrap(uint16_t sequence_number);
  // Rebuilds the missing media packets of `group`. Returns true when the
  // group is complete afterwards.
  bool RepairGroup(Group& group, Timestamp now);
  int MissingInGroup(const Group& group) const;
  // Releases every frame that is complete or out of time.
  Timestamp ReleaseReadyFrames(Timestamp now);
  void ReleaseRange(uint32_t begin, uint32_t end, Timestamp now,
                    uint32_t frame_timestamp);

  const ReassemblerConfig config_;
  // Live view of `config_.straggler_grace_ms`, set by the session.
  int straggler_grace_ms_;
  // Live view of `config_.dead_gap_timeout_ms`, set by the session.
  int dead_gap_timeout_ms_;
  const DeliverRtp deliver_;

  uint32_t highest_sequence_ = 0;
  bool have_sequence_ = false;
  uint32_t next_release_ = 0;
  bool started_ = false;
  // Sequences that were released as part of a frame but were missing at
  // the time: holes the receiver can only fill with RTX. Everything else
  // behind `next_release_` was delivered.
  std::set<uint32_t> released_gaps_;
  // The released gaps with the time each was released at: the watchdog
  // state. An entry leaves when the gap fills (RTX or a very late
  // original) or when the watchdog fires on it.
  std::map<uint32_t, Timestamp> open_gaps_;
  std::map<uint32_t, PendingPacket> pending_;  // Keyed by extended sequence.
  std::map<uint32_t, Group> groups_;           // Keyed by first sequence.

  // Receive health: outcome of every frame released inside the health
  // window (complete = parity repair included, and the frame's transport
  // delay), pruned on release and on read, and the run of incomplete
  // frames at the tail.
  struct FrameOutcome {
    Timestamp released_at;
    bool complete;
    int64_t delay_ms;
  };
  std::deque<FrameOutcome> frame_outcomes_;
  uint32_t consecutive_incomplete_ = 0;
  std::function<void(uint32_t sequence, Timestamp now)> dead_gap_callback_;

  ReassemblerStats stats_;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_REASSEMBLER_H_
