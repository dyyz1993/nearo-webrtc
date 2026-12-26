/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_reassembler.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "modules/multipath/erasure_coder.h"
#include "modules/multipath/multipath_protocol.h"
#include "rtc_base/byte_order.h"
#include "rtc_base/checks.h"

namespace webrtc {
namespace multipath {
namespace {

struct RtpFields {
  bool valid = false;
  bool marker = false;
  uint16_t sequence_number = 0;
  uint32_t timestamp = 0;
};

RtpFields ParseRtp(std::span<const uint8_t> rtp) {
  RtpFields fields;
  if (rtp.size() < 12 || (rtp[0] >> 6) != 2) {
    return fields;
  }
  fields.valid = true;
  fields.marker = (rtp[1] & 0x80) != 0;
  fields.sequence_number = GetBE16(rtp.subspan(2, 2));
  fields.timestamp = GetBE32(rtp.subspan(4, 4));
  return fields;
}

Timestamp Latest(Timestamp a, Timestamp b) {
  return a > b ? a : b;
}

Timestamp Earliest(Timestamp a, Timestamp b) {
  return a < b ? a : b;
}

}  // namespace

PathReassembler::PathReassembler(ReassemblerConfig config, DeliverRtp deliver)
    : config_(config), straggler_grace_ms_(config.straggler_grace_ms),
      dead_gap_timeout_ms_(config.dead_gap_timeout_ms),
      deliver_(std::move(deliver)) {}

PathReassembler::~PathReassembler() = default;

uint32_t PathReassembler::Unwrap(uint16_t sequence_number) {
  if (!have_sequence_) {
    have_sequence_ = true;
    highest_sequence_ = sequence_number;
    return highest_sequence_;
  }
  // Signed distance to the newest sequence number seen.
  const int32_t diff = static_cast<int16_t>(
      static_cast<uint16_t>(sequence_number) -
      static_cast<uint16_t>(highest_sequence_ & 0xFFFF));
  const uint32_t extended =
      static_cast<uint32_t>(static_cast<int64_t>(highest_sequence_) + diff);
  if (extended > highest_sequence_) {
    highest_sequence_ = extended;
  }
  return extended;
}

void PathReassembler::OnOtherRtp(std::span<const uint8_t> rtp,
                                 Timestamp arrival) {
  deliver_(rtp, arrival, false);
}

void PathReassembler::OnMediaPacket(std::span<const uint8_t> rtp,
                                    Timestamp arrival) {
  const RtpFields fields = ParseRtp(rtp);
  if (!fields.valid) {
    return;
  }
  const uint32_t sequence = Unwrap(fields.sequence_number);
  if (!started_) {
    started_ = true;
    next_release_ = sequence;
  }
  if (sequence < next_release_) {
    if (stats_.frames_released > 0) {
      // Straggler of a frame that was already released. The RTP stack
      // dedupes it, and a gap fill past the release point is how RTX
      // completes a frame the deadline already released with a hole.
      ++stats_.stragglers_passed;
      // If this closes a released gap, the watchdog stops counting it.
      open_gaps_.erase(sequence);
      deliver_(rtp, arrival, false);
      return;
    }
    // Nothing was released yet: the first packets took a slower path, so
    // the stream really starts earlier than the first arrival suggested.
    next_release_ = sequence;
  }
  auto [it, inserted] = pending_.try_emplace(sequence);
  if (!inserted) {
    ++stats_.duplicate_packets;
    return;
  }
  it->second.data = Buffer(rtp.data(), rtp.size());
  it->second.arrival = arrival;
  it->second.timestamp = fields.timestamp;
  it->second.marker = fields.marker;
  ++stats_.media_packets;
  Pump(arrival);
}

void PathReassembler::OnParity(std::span<const uint8_t> payload,
                               Timestamp arrival) {
  ParityMessage message;
  std::span<const uint8_t> symbol;
  if (!ParseParityHeader(payload, &message, &symbol)) {
    return;
  }
  const uint32_t first = Unwrap(static_cast<uint16_t>(message.first_seq));
  if (!started_) {
    started_ = true;
    next_release_ = first;
  }
  if (first + message.media_count <= next_release_) {
    if (stats_.frames_released > 0 || !message.last_group_of_frame) {
      // The group belongs to a frame that was released already, or sits
      // before a stream start that a later group already confirmed.
      return;
    }
    // Nothing was released yet and this group closes a frame: the stream
    // starts with this group.
    next_release_ = first;
  }
  Group& group = groups_[first];
  if (group.parity.empty()) {
    group.timestamp = message.rtp_timestamp;
    group.first_seq = first;
    group.media_total = message.media_count;
    group.parity_total = message.parity_count;
    group.symbol_length = message.symbol_length;
    group.last_packet_length = message.last_packet_length;
    group.last_of_frame = message.last_group_of_frame;
    for (int i = 0; i < message.parity_count; ++i) {
      group.parity.push_back(Buffer());
    }
    group.first_arrival = arrival;
    group.last_arrival = arrival;
  } else if (group.media_total != message.media_count ||
             group.parity_total != message.parity_count ||
             group.symbol_length != message.symbol_length) {
    return;
  }
  if (message.last_group_of_frame) {
    group.last_of_frame = true;
  }
  Buffer& slot = group.parity[message.parity_index];
  if (slot.empty()) {
    slot = Buffer(symbol.data(), symbol.size());
    ++group.parity_count;
    ++stats_.parity_packets;
    stats_.parity_bytes += payload.size() + kPathFrameHeaderSize;
  }
  group.last_arrival = Latest(group.last_arrival, arrival);
  Pump(arrival);
}

int PathReassembler::MissingInGroup(const Group& group) const {
  int missing = 0;
  for (uint32_t sequence = group.first_seq;
       sequence < group.first_seq + group.media_total; ++sequence) {
    if (pending_.find(sequence) == pending_.end()) {
      ++missing;
    }
  }
  return missing;
}

bool PathReassembler::RepairGroup(Group& group, Timestamp now) {
  const size_t k = static_cast<size_t>(group.media_total);
  const size_t m = static_cast<size_t>(group.parity_total);
  // The sender coded length-prefixed symbols: two bytes of packet size,
  // then the packet, zero padded to `symbol_length`. The same construction
  // here, and a repaired symbol carries its own exact length back.
  std::vector<ReedSolomonCoder::Symbol> media(k);
  std::vector<ReedSolomonCoder::Symbol> parity(m);
  std::vector<ReedSolomonCoder::MutableSymbol> restored(k);
  std::vector<bool> was_missing(k, false);
  std::vector<Buffer> padded;
  std::vector<Buffer> rebuilt;
  for (size_t i = 0; i < k; ++i) {
    auto it = pending_.find(group.first_seq + static_cast<uint32_t>(i));
    if (it == pending_.end()) {
      rebuilt.push_back(
          Buffer::CreateUninitializedWithSize(group.symbol_length));
      restored[i] = ReedSolomonCoder::MutableSymbol(rebuilt.back());
      was_missing[i] = true;
      continue;
    }
    const std::span<const uint8_t> original(it->second.data.data(),
                                            it->second.data.size());
    padded.push_back(Buffer::CreateWithCapacity(group.symbol_length));
    Buffer& symbol = padded.back();
    symbol.AppendData(static_cast<uint8_t>(original.size() >> 8));
    symbol.AppendData(static_cast<uint8_t>(original.size() & 0xFF));
    symbol.AppendData(original);
    symbol.SetSize(group.symbol_length);
    // Deterministic tail, exactly like the sender's.
    std::fill(std::next(symbol.begin(), static_cast<std::ptrdiff_t>(original.size() + 2)),
              symbol.end(), 0);
    media[i] = ReedSolomonCoder::Symbol(symbol);
  }
  for (size_t j = 0; j < m; ++j) {
    if (!group.parity[j].empty()) {
      parity[j] = ReedSolomonCoder::Symbol(group.parity[j].data(),
                                           group.parity[j].size());
    }
  }
  if (!ReedSolomonCoder::Decode(media, parity, restored)) {
    ++stats_.group_decode_failures;
    return false;
  }
  ++stats_.group_decodes;
  for (size_t i = 0; i < k; ++i) {
    if (!was_missing[i]) {
      continue;
    }
    const uint32_t sequence = group.first_seq + static_cast<uint32_t>(i);
    if (sequence < next_release_) {
      // Part of this group was already released past its deadline. The
      // released packets are gone, so do not resurrect them; the decode is
      // still complete for everything the RTP stack has not seen yet.
      continue;
    }
    // The symbol's own prefix tells the exact packet size.
    const std::span<const uint8_t> restored_symbol = restored[i];
    const size_t length = restored_symbol.size() >= 2
                              ? (static_cast<size_t>(restored_symbol[0]) << 8) |
                                    restored_symbol[1]
                              : 0;
    PendingPacket packet;
    packet.data = Buffer(restored_symbol.subspan(2, length));
    packet.arrival = now;
    packet.timestamp = group.timestamp;
    packet.marker = false;  // The rebuilt RTP header keeps the original bit.
    packet.recovered = true;
    pending_.emplace(sequence, std::move(packet));
    ++stats_.packets_recovered;
    ++stats_.media_packets;
  }
  return true;
}

void PathReassembler::ReleaseRange(uint32_t begin,
                                   uint32_t end,
                                   Timestamp now,
                                   uint32_t frame_timestamp) {
  const uint32_t expected = end - begin + 1;
  uint32_t present = 0;
  bool any_recovered = false;
  bool have_first_arrival = false;
  Timestamp first_arrival = now;
  // The gaps have to be recorded while the packets are still in
  // `pending_`: the delivery pass below erases them, and a second look
  // would call every sequence of the range a gap - delivered packets
  // included.
  std::vector<uint32_t> missing;
  for (uint32_t sequence = begin; sequence <= end; ++sequence) {
    auto it = pending_.find(sequence);
    if (it == pending_.end()) {
      missing.push_back(sequence);
      continue;
    }
    ++present;
    any_recovered |= it->second.recovered;
    if (!have_first_arrival) {
      have_first_arrival = true;
      first_arrival = it->second.arrival;
    }
    if (deliver_) {
      deliver_(it->second.data, it->second.arrival, it->second.recovered);
    }
    pending_.erase(it);
  }
  next_release_ = end + 1;
  for (const uint32_t sequence : missing) {
    released_gaps_.insert(sequence);
    // The watchdog: from here the gap has `dead_gap_timeout_ms_` to be
    // filled by RTX (or a very late original), or the receiver is stuck
    // behind an unrecoverable hole and needs a key frame.
    open_gaps_.insert_or_assign(sequence, now);
  }
  ++stats_.frames_released;
  const bool complete = present == expected;
  if (complete) {
    ++stats_.frames_complete;
    if (any_recovered) {
      ++stats_.frames_repaired;
    }
  } else {
    ++stats_.frames_incomplete;
  }
  // The health window sees the same verdict the counters do, one entry per
  // release, pruned here so it cannot grow past the window of the newest
  // release. The frame's transport delay rides along: release time minus
  // the wire RTP timestamp. The stamp base is unknown (the RTP sender
  // picks one per stream), so only differences of these delays mean
  // anything; see `Health`.
  const int64_t frame_delay_ms =
      now.ms() - static_cast<int64_t>(frame_timestamp) / 90;
  frame_outcomes_.emplace_back(now, complete, frame_delay_ms);
  while (!frame_outcomes_.empty() &&
         (now - frame_outcomes_.front().released_at).ms() >
             kReceiveHealthWindowMs) {
    frame_outcomes_.pop_front();
  }
  consecutive_incomplete_ = complete ? 0 : consecutive_incomplete_ + 1;
  if (have_first_arrival) {
    const int64_t hold_ms = (now - first_arrival).ms();
    stats_.total_hold_ms += hold_ms;
    stats_.max_hold_ms = std::max(stats_.max_hold_ms, hold_ms);
  }
}

Timestamp PathReassembler::ReleaseReadyFrames(Timestamp now) {
  const TimeDelta grace = TimeDelta::Millis(straggler_grace_ms_);
  // A damaged frame waits for stragglers at least as long as the grace:
  // releasing it earlier would hand the RTP stack a hole that reordering
  // was about to fill, and the retransmission round that follows costs a
  // full round trip.
  const TimeDelta hold = std::max(TimeDelta::Millis(config_.frame_hold_ms),
                                  grace);
  Timestamp wake = Timestamp::PlusInfinity();
  // The deadline of the frame the scan stopped on. When every earlier wake
  // has already passed, this is the next event worth waking for.
  Timestamp deferred_deadline = Timestamp::PlusInfinity();

  // The dead gap watchdog: a released gap the RTX path has not filled
  // within the timeout never fills - the packet is gone, and every frame
  // behind it stays undecodable until the next key frame. One fire per
  // gap; the session decides what to do about it (rate limited key frame
  // request).
  for (auto it = open_gaps_.begin(); it != open_gaps_.end();) {
    if (it->second + TimeDelta::Millis(dead_gap_timeout_ms_) <= now) {
      ++stats_.dead_gaps;
      if (dead_gap_callback_) {
        dead_gap_callback_(it->first, now);
      }
      it = open_gaps_.erase(it);
    } else {
      ++it;
    }
  }

  for (;;) {
    // Groups of frames that were released are of no further use.
    while (!groups_.empty() &&
           groups_.begin()->first + groups_.begin()->second.media_total <=
               next_release_) {
      groups_.erase(groups_.begin());
    }
    while (!released_gaps_.empty() &&
           *released_gaps_.begin() + 8192 < next_release_) {
      released_gaps_.erase(released_gaps_.begin());
    }

    auto first_pending = pending_.lower_bound(next_release_);
    // A group may straddle `next_release_` when a frame was released past
    // its deadline with a partially delivered group. Its parity still
    // protects the unreleased tail, so scan from the first live group.
    auto first_group = groups_.begin();
    if (first_pending == pending_.end() && first_group == groups_.end()) {
      break;
    }

    // The frame that starts at `next_release_`: a group may cover it even
    // when every one of its media packets was lost.
    const bool frame_is_group =
        first_group != groups_.end() &&
        (first_pending == pending_.end() ||
         first_group->first <= first_pending->first);
    const uint32_t frame_timestamp =
        frame_is_group ? first_group->second.timestamp
                       : first_pending->second.timestamp;

    // Walk the pending packets that belong to this frame.
    uint32_t last_media_sequence = next_release_;
    bool marker_seen = false;
    uint32_t marker_sequence = 0;
    std::optional<uint32_t> next_frame_start;
    Timestamp frame_last_arrival = Timestamp::MinusInfinity();
    Timestamp frame_first_arrival = Timestamp::PlusInfinity();
    for (auto p = first_pending; p != pending_.end(); ++p) {
      if (p->second.timestamp != frame_timestamp) {
        next_frame_start = p->first;
        break;
      }
      last_media_sequence = p->first;
      frame_last_arrival = Latest(frame_last_arrival, p->second.arrival);
      frame_first_arrival = Earliest(frame_first_arrival, p->second.arrival);
      if (p->second.marker && !marker_seen) {
        marker_seen = true;
        marker_sequence = p->first;
      }
    }
    for (auto g = first_group; g != groups_.end(); ++g) {
      if (g->second.timestamp != frame_timestamp) {
        continue;
      }
      frame_last_arrival = Latest(frame_last_arrival, g->second.last_arrival);
      frame_first_arrival =
          Earliest(frame_first_arrival, g->second.first_arrival);
    }

    // Frame end: the first packet of the next frame, the marker packet or
    // a parity header that closes the frame, whichever comes first.
    std::optional<uint32_t> end;
    if (next_frame_start) {
      end = *next_frame_start - 1;
    }
    if (marker_seen && (!end || marker_sequence <= *end)) {
      end = marker_sequence;
    }
    for (auto g = first_group; g != groups_.end(); ++g) {
      if (!g->second.last_of_frame || g->second.timestamp != frame_timestamp) {
        continue;
      }
      const uint32_t group_end = g->first + g->second.media_total - 1;
      if (!end || group_end <= *end) {
        end = group_end;
      }
    }
    const uint32_t range_end = end.value_or(last_media_sequence);

    // Repair what the parity can repair and decide what is still worth
    // waiting for.
    bool resolved = true;
    for (auto g = first_group; g != groups_.end() && g->first <= range_end;
         ++g) {
      Group& group = g->second;
      if (group.complete || group.given_up) {
        continue;
      }
      const int missing = MissingInGroup(group);
      if (missing == 0) {
        group.complete = true;
        continue;
      }
      // A packet that is missing right now may still be on a slower path.
      // Only once the group has been quiet for `straggler_grace_ms` is a
      // gap a loss.
      const bool quiet = now >= group.last_arrival + grace;
      if (group.parity_count > 0 && group.parity_count >= missing) {
        if (quiet && RepairGroup(group, now)) {
          group.complete = true;
          continue;
        }
        if (quiet && group.parity_count == group.parity_total) {
          // Every parity packet the sender added is here and the group
          // still does not decode. Let RTX finish it.
          group.given_up = true;
          continue;
        }
        resolved = false;
        wake = Earliest(wake, group.last_arrival + grace);
        continue;
      }
      if (group.parity_count == group.parity_total) {
        // Everything the sender added for this group is here and it is not
        // enough. Let RTX finish it once stragglers had their chance.
        if (quiet) {
          group.given_up = true;
        } else {
          resolved = false;
          wake = Earliest(wake, group.last_arrival + grace);
        }
      } else {
        // Parity is still on its way or was lost: only the frame deadline
        // can end this.
        resolved = false;
      }
    }

    // Sequence numbers that no known group protects can only come back as
    // stragglers from a slower path.
    for (uint32_t sequence = next_release_; sequence <= range_end;
         ++sequence) {
      if (pending_.find(sequence) != pending_.end()) {
        continue;
      }
      bool covered = false;
      for (auto g = first_group; g != groups_.end() && g->first <= sequence;
           ++g) {
        if (sequence < g->first + g->second.media_total) {
          covered = true;
          break;
        }
      }
      if (covered) {
        continue;
      }
      if (frame_last_arrival.IsFinite() &&
          now < frame_last_arrival + grace) {
        resolved = false;
        wake = Earliest(wake, frame_last_arrival + grace);
      }
    }

    const Timestamp deadline =
        frame_first_arrival.IsFinite() ? frame_first_arrival + hold
                                       : now + hold;
    wake = Earliest(wake, deadline);

    if (resolved && end && range_end >= next_release_) {
      ReleaseRange(next_release_, range_end, now, frame_timestamp);
      continue;
    }
    if (now >= deadline) {
      if (range_end < next_release_) {
        // Nothing of this frame is left to release. Keep the deadline so
        // the scan resumes when it passes rather than spinning on the same
        // state.
        deferred_deadline = deadline;
        break;
      }
      // Out of time. Before the gaps go to NACK/RTX, take what the parity
      // that already arrived can rebuild: a repaired gap is the same bytes
      // the receiver is waiting for, and a hole released to the RTP stack
      // costs a round trip per frame and holds every frame behind it.
      for (auto g = first_group;
           g != groups_.end() && g->first <= range_end; ++g) {
        Group& group = g->second;
        if (group.complete || group.given_up) {
          continue;
        }
        const int missing = MissingInGroup(group);
        if (group.parity_count > 0 && group.parity_count >= missing &&
            RepairGroup(group, now)) {
          group.complete = true;
        }
      }
      ReleaseRange(next_release_, range_end, now, frame_timestamp);
      continue;
    }
    deferred_deadline = deadline;
    break;
  }
  // The watchdog's own deadline rides in the wake, so an unfilled gap
  // wakes the pump even when the media is quiet.
  for (const auto& [sequence, released_at] : open_gaps_) {
    wake = Earliest(wake,
                    released_at + TimeDelta::Millis(dead_gap_timeout_ms_));
  }
  // `wake` collects every deadline the scan saw, including ones that have
  // already passed while a group still holds the frame. Do not let a stale
  // wake hide the frame deadline: return the earliest event that is still
  // ahead of `now`, or infinity when there is none.
  if (wake > now) {
    return wake;
  }
  if (deferred_deadline > now) {
    return deferred_deadline;
  }
  return Timestamp::PlusInfinity();
}

Timestamp PathReassembler::Pump(Timestamp now) {
  return ReleaseReadyFrames(now);
}

bool PathReassembler::RtxStillNeeded(uint16_t sequence_number) const {
  if (!started_ || stats_.frames_released == 0) {
    return true;
  }
  const int16_t distance =
      static_cast<int16_t>(static_cast<uint16_t>(
          sequence_number - static_cast<uint16_t>(next_release_ & 0xFFFF)));
  if (distance >= 0) {
    return true;  // A frame that has not been released yet.
  }
  const uint32_t extended =
      static_cast<uint32_t>(static_cast<int64_t>(next_release_) + distance);
  return released_gaps_.count(extended) > 0;
}

void PathReassembler::OnRtxFilled(uint16_t sequence_number) {
  if (!started_) {
    return;
  }
  const int16_t distance =
      static_cast<int16_t>(static_cast<uint16_t>(
          sequence_number - static_cast<uint16_t>(next_release_ & 0xFFFF)));
  if (distance >= 0) {
    return;  // Not released yet: nothing to unwatch.
  }
  const uint32_t extended =
      static_cast<uint32_t>(static_cast<int64_t>(next_release_) + distance);
  open_gaps_.erase(extended);
}

ReassemblerStats PathReassembler::stats() const {
  ReassemblerStats result = stats_;
  result.pending_packets = pending_.size();
  result.open_gaps = open_gaps_.size();
  return result;
}

ReceiveHealthStats PathReassembler::Health(Timestamp now) {
  ReceiveHealthStats health;
  health.incomplete_run = consecutive_incomplete_;
  // Prune by `now`, not by the newest release: a stream whose frames have
  // stopped coming out (a decoder stuck behind a picture that died) has to
  // drain its window instead of resting on the good frames of the past.
  while (!frame_outcomes_.empty() &&
         (now - frame_outcomes_.front().released_at).ms() >
             kReceiveHealthWindowMs) {
    frame_outcomes_.pop_front();
  }
  health.window_frames = static_cast<uint32_t>(frame_outcomes_.size());
  if (frame_outcomes_.empty()) {
    health.health_share = 1.0;
    return health;
  }
  uint32_t complete = 0;
  int64_t delay_sum_ms = 0;
  health.delay_min_ms = frame_outcomes_.front().delay_ms;
  health.delay_max_ms = frame_outcomes_.front().delay_ms;
  for (const FrameOutcome& outcome : frame_outcomes_) {
    complete += outcome.complete ? 1 : 0;
    health.window_incomplete += outcome.complete ? 0 : 1;
    delay_sum_ms += outcome.delay_ms;
    health.delay_min_ms = std::min(health.delay_min_ms, outcome.delay_ms);
    health.delay_max_ms = std::max(health.delay_max_ms, outcome.delay_ms);
  }
  health.health_share =
      static_cast<double>(complete) / static_cast<double>(health.window_frames);
  health.delay_avg_ms =
      delay_sum_ms / static_cast<int64_t>(health.window_frames);
  return health;
}

}  // namespace multipath
}  // namespace webrtc
