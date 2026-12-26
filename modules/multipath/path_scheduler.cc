/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_scheduler.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "modules/multipath/erasure_coder.h"
#include "rtc_base/byte_order.h"
#include "rtc_base/checks.h"

namespace webrtc {
namespace multipath {
namespace {

constexpr TimeDelta kFrameHistory = TimeDelta::Seconds(3);
constexpr TimeDelta kPathDownRetry = TimeDelta::Millis(20);
constexpr double kBytesPerKbit = 125.0;  // 1000 bits / 8.
constexpr double kMediaCapWindowSeconds = 0.03;

// Minimal RTP header parse. The scheduler only needs the fields that identify
// the frame; the packet itself is forwarded untouched.
struct RtpHeaderFields {
  bool valid = false;
  bool marker = false;
  int payload_type = 0;
  uint16_t sequence_number = 0;
  uint32_t timestamp = 0;
  uint32_t ssrc = 0;
};

RtpHeaderFields ParseRtpHeader(std::span<const uint8_t> packet) {
  RtpHeaderFields fields;
  if (packet.size() < 12 || (packet[0] >> 6) != 2) {
    return fields;
  }
  fields.valid = true;
  fields.marker = (packet[1] & 0x80) != 0;
  fields.payload_type = packet[1] & 0x7F;
  fields.sequence_number = GetBE16(packet.subspan(2, 2));
  fields.timestamp = GetBE32(packet.subspan(4, 4));
  fields.ssrc = GetBE32(packet.subspan(8, 4));
  return fields;
}

}  // namespace

PathScheduler::PathScheduler(Config config, Callbacks callbacks)
    : config_(config), callbacks_(std::move(callbacks)) {
  RTC_DCHECK_GE(config_.erasure_max_media, 1);
  RTC_DCHECK_LT(config_.erasure_max_media, 255);
  parity_cache_.assign(config_.erasure_max_media, -1);
}

PathScheduler::~PathScheduler() = default;

void PathScheduler::SetPaths(const std::vector<SchedulerPath>& paths) {
  std::vector<PathSlot> next;
  next.reserve(paths.size());
  for (const SchedulerPath& path : paths) {
    PathSlot slot;
    slot.config = path;
    slot.stats.id = path.id;
    slot.stats.rate_kbps = path.rate_kbps;
    for (const PathSlot& existing : slots_) {
      if (existing.config.id == path.id) {
        slot.credits = existing.credits;
        slot.last_refill_ms = existing.last_refill_ms;
        slot.down_until_ms = existing.down_until_ms;
        slot.stats = existing.stats;
        slot.stats.rate_kbps = path.rate_kbps;
        break;
      }
    }
    // A path banks `bucket_ms` of its rate, never less than two packets.
    slot.bucket = std::max<double>(
        config_.bucket_min_bytes,
        path.rate_kbps * kBytesPerKbit * config_.bucket_ms / 1000.0);
    slot.credits = std::min(slot.credits, slot.bucket);
    next.push_back(std::move(slot));
  }
  slots_ = std::move(next);
  if (round_robin_ >= static_cast<int>(slots_.size())) {
    round_robin_ = 0;
  }
}

void PathScheduler::SetErasureLoss(double loss_ratio) {
  if (loss_ratio == erasure_loss_) {
    return;
  }
  erasure_loss_ = loss_ratio;
  parity_cache_.assign(config_.erasure_max_media, -1);
}

void PathScheduler::SetMediaRateCapKbps(int cap_kbps) {
  if (cap_kbps == media_rate_cap_kbps_) {
    return;
  }
  media_rate_cap_kbps_ = cap_kbps;
  // The cap is a token bucket with a short window, so a keyframe burst can
  // borrow a little but never for long.
  media_cap_credits_ =
      std::min(media_cap_credits_, media_rate_cap_kbps_ * kBytesPerKbit *
                                       kMediaCapWindowSeconds);
}

auto PathScheduler::FindSlot(const std::string& path_id) -> PathSlot* {
  for (PathSlot& slot : slots_) {
    if (slot.config.id == path_id) {
      return &slot;
    }
  }
  return nullptr;
}

std::vector<std::string> PathScheduler::RankedControlPaths(size_t count) const {
  std::vector<const PathSlot*> ordered;
  for (const PathSlot& slot : slots_) {
    ordered.push_back(&slot);
  }
  std::stable_sort(ordered.begin(), ordered.end(),
                   [](const PathSlot* a, const PathSlot* b) {
                     if (a->config.rtt_ms != b->config.rtt_ms) {
                       return a->config.rtt_ms < b->config.rtt_ms;
                     }
                     return a->config.loss_ratio < b->config.loss_ratio;
                   });
  std::vector<std::string> ids;
  for (const PathSlot* slot : ordered) {
    if (ids.size() == count) {
      break;
    }
    ids.push_back(slot->config.id);
  }
  return ids;
}

bool PathScheduler::SendOnPath(const std::string& path_id,
                               PathFrameType type,
                               std::span<const uint8_t> payload) {
  PathSlot* slot = FindSlot(path_id);
  if (!slot) {
    return false;
  }
  if (!callbacks_.send || !callbacks_.send(path_id, type, payload)) {
    ++stats_.send_failures;
    return false;
  }
  const size_t wire_bytes = payload.size() + kPathFrameHeaderSize;
  slot->stats.control_bytes += wire_bytes;
  ++stats_.control_packets;
  stats_.control_bytes += wire_bytes;
  return true;
}

size_t PathScheduler::SendRedundant(PathFrameType type,
                                    std::span<const uint8_t> payload) {
  const size_t copies =
      std::max<size_t>(1, static_cast<size_t>(config_.control_redundancy));
  size_t sent = 0;
  for (const std::string& id : RankedControlPaths(copies)) {
    if (SendOnPath(id, type, payload)) {
      ++sent;
    }
  }
  return sent;
}

void PathScheduler::EnqueueRtcp(std::span<const uint8_t> packet,
                                Timestamp /*now*/) {
  // RTCP never waits behind video: it goes out at once on redundant paths.
  SendRedundant(PathFrameType::kRtcp, packet);
}

void PathScheduler::EnqueueRtp(std::span<const uint8_t> packet,
                               const PacketOptions& options,
                               Timestamp now) {
  const RtpHeaderFields header = ParseRtpHeader(packet);
  if (!header.valid) {
    return;
  }
  const bool is_media = header.payload_type == config_.media_payload_type &&
                        header.ssrc == config_.media_ssrc;
  if (is_media) {
    frame_first_seen_ms_.emplace(header.timestamp, now.ms());
    frame_order_.push_back(header.timestamp);
  }
  queue_.emplace_back(Buffer(packet.data(), packet.size()),
                      is_media ? ScheduledClass::kMedia
                               : ScheduledClass::kRetransmission,
                      options, header.timestamp, true);
  // A closing group appends its parity right after this packet, which keeps
  // parity in step with the media it protects.
  if (is_media) {
    AddMediaPacket(header.ssrc, header.sequence_number, header.timestamp,
                   header.marker, packet, now);
  }
  while (!frame_order_.empty() &&
         now.ms() - frame_first_seen_ms_[frame_order_.front()] >
             kFrameHistory.ms()) {
    frame_first_seen_ms_.erase(frame_order_.front());
    frame_order_.pop_front();
  }
}

int PathScheduler::ParityFor(int media_count) {
  RTC_DCHECK_GE(media_count, 1);
  RTC_DCHECK_LE(media_count, config_.erasure_max_media);
  int& cached = parity_cache_[media_count - 1];
  if (cached < 0) {
    cached = ReedSolomonCoder::ParityCount(
        media_count, erasure_loss_, config_.erasure_failure_target);
  }
  return cached;
}

void PathScheduler::AddMediaPacket(uint32_t ssrc,
                                   uint16_t seq,
                                   uint32_t timestamp,
                                   bool marker,
                                   std::span<const uint8_t> packet,
                                   Timestamp now) {
  if (group_ && (group_->timestamp != timestamp ||
                 group_->expected_next_seq != seq ||
                 static_cast<int>(group_->media.size()) >=
                     config_.erasure_max_media)) {
    // A gap or a full group: protect what is there as a group of its own.
    CloseGroup(false, now);
  }
  if (!group_) {
    group_.emplace();
    group_->ssrc = ssrc;
    group_->timestamp = timestamp;
    group_->first_seq = seq;
  }
  group_->media.emplace_back(packet.data(), packet.size());
  group_->last_packet_length = packet.size();
  group_->expected_next_seq = static_cast<uint16_t>(seq + 1);
  if (marker) {
    CloseGroup(true, now);
  }
}

void PathScheduler::CloseGroup(bool last_of_frame, Timestamp now) {
  if (!group_ || group_->media.empty()) {
    group_.reset();
    return;
  }
  const int k = static_cast<int>(group_->media.size());
  // The coder runs on length-prefixed symbols: two bytes of size, then the
  // packet, zero padded at the tail. The wire packets keep their exact
  // sizes - they differ from packet to packet because the dependency
  // descriptor does - and the prefix is what lets the receiver restore an
  // exact repaired packet.
  size_t symbol_length = 0;
  for (const Buffer& media : group_->media) {
    symbol_length = std::max(symbol_length, media.size() + 2);
  }
  std::vector<Buffer> coded;
  coded.reserve(group_->media.size());
  for (const Buffer& media : group_->media) {
    Buffer symbol = Buffer::CreateWithCapacity(symbol_length);
    symbol.AppendData(static_cast<uint8_t>(media.size() >> 8));
    symbol.AppendData(static_cast<uint8_t>(media.size() & 0xFF));
    symbol.AppendData(media);
    symbol.SetSize(symbol_length);
    // The tail is part of the coded symbol: it has to be deterministic or
    // the receiver's verification of a repair would compare its own tail
    // against this one.
    std::fill(std::next(symbol.begin(), static_cast<std::ptrdiff_t>(media.size() + 2)),
              symbol.end(), 0);
    coded.push_back(std::move(symbol));
  }

  // Parity budget: a share of the media bytes of this group plus a floor
  // rate that accrues over time. The share keeps parity near 45% of the
  // bytes at most; the floor is what lets a one packet frame carry the ten
  // parity packets it needs at 20% loss.
  const int64_t elapsed_ms =
      std::max<int64_t>(0, now.ms() - parity_last_refill_ms_);
  parity_last_refill_ms_ = now.ms();
  parity_tokens_ = std::min<double>(
      parity_tokens_ +
          config_.parity_share_of_media * symbol_length * k +
          config_.parity_floor_kbps * kBytesPerKbit * elapsed_ms / 1000.0,
      config_.parity_burst_bytes);

  const int wanted = ParityFor(k);
  const size_t per_packet = symbol_length + kParityHeaderSize;
  int parity_count =
      std::min<int>(wanted, static_cast<int>(parity_tokens_ / per_packet));
  parity_tokens_ -= parity_count * per_packet;
  if (parity_count < wanted) {
    ++stats_.parity_short_groups;
  }

  if (parity_count > 0) {
    std::vector<ReedSolomonCoder::Symbol> media;
    media.reserve(k);
    for (const Buffer& packet : coded) {
      media.emplace_back(packet.data(), packet.size());
    }
    const std::vector<std::vector<uint8_t>> parity =
        ReedSolomonCoder::Encode(media, parity_count);
    for (int j = 0; j < parity_count; ++j) {
      ParityMessage message;
      message.ssrc = group_->ssrc;
      message.rtp_timestamp = group_->timestamp;
      message.first_seq = group_->first_seq;
      message.media_count = static_cast<uint16_t>(k);
      message.parity_count = static_cast<uint16_t>(parity_count);
      message.parity_index = static_cast<uint16_t>(j);
      message.symbol_length = static_cast<uint16_t>(symbol_length);
      message.last_packet_length =
          group_->last_packet_length < symbol_length
              ? static_cast<uint16_t>(group_->last_packet_length)
              : 0;
      message.last_group_of_frame = last_of_frame;
      Buffer payload = Buffer::CreateWithCapacity(kParityHeaderSize + symbol_length);
      WriteParityHeader(message, &payload);
      payload.AppendData(parity[j]);
      queue_.emplace_back(std::move(payload), ScheduledClass::kParity,
                          PacketOptions(), group_->timestamp, false);
    }
  }
  ++stats_.groups_coded;
  group_.reset();
}

// A path that has not carried media for this long counts as idle, and its
// probe padding may use the whole bucket.
constexpr int64_t kProbeIdleMediaGapMs = 50;

void PathScheduler::Refill(Timestamp now) {
  for (PathSlot& slot : slots_) {
    const int64_t elapsed =
        std::max<int64_t>(0, now.ms() - slot.last_refill_ms);
    slot.last_refill_ms = now.ms();
    if (slot.config.rate_kbps <= 0) {
      slot.credits = 0;
      continue;
    }
    slot.credits = std::min(slot.bucket,
                            slot.credits + slot.config.rate_kbps *
                                              kBytesPerKbit * elapsed / 1000.0);
  }
  if (media_rate_cap_kbps_ > 0) {
    const int64_t elapsed =
        std::max<int64_t>(0, now.ms() - media_cap_last_refill_ms_);
    media_cap_last_refill_ms_ = now.ms();
    media_cap_credits_ = std::min(
        media_rate_cap_kbps_ * kBytesPerKbit * kMediaCapWindowSeconds,
        media_cap_credits_ + media_rate_cap_kbps_ * kBytesPerKbit * elapsed /
                                 1000.0);
  }
}

int PathScheduler::PickSlot(size_t bytes, int64_t now_ms) {
  const int count = static_cast<int>(slots_.size());
  int best = -1;
  for (int n = 0; n < count; ++n) {
    const int index = (round_robin_ + n) % count;
    const PathSlot& slot = slots_[index];
    if (slot.config.rate_kbps <= 0 || now_ms < slot.down_until_ms) {
      continue;
    }
    // A path with a full bucket may take a packet larger than its bucket
    // and go into debt.
    if (slot.credits < std::min<double>(bytes, slot.bucket)) {
      continue;
    }
    if (best < 0 || slot.credits > slots_[best].credits) {
      best = index;
    }
  }
  if (best >= 0) {
    round_robin_ = (best + 1) % count;
  }
  return best;
}

bool PathScheduler::IsStale(const QueuedPacket& packet, Timestamp now) const {
  if (packet.frame == kNoFrame) {
    return false;
  }
  // While the set is still connecting the only frames queued are the ones
  // the receiver is waiting for, and aging them off would throw away the
  // very key frame the display needs. The age limit starts to bite once
  // media has been flowing for a stretch - which is when fresher frames
  // can actually overtake the queue head and a stale one only wastes wire
  // time.
  if (!has_sent_media_ ||
      now.ms() - first_media_ms_ < config_.aging_grace_ms) {
    return false;
  }
  const auto it = frame_first_seen_ms_.find(packet.frame);
  const int limit = packet.clazz == ScheduledClass::kRetransmission
                        ? config_.rtx_max_age_ms
                        : config_.frame_max_age_ms;
  // A frame older than the history window is stale for sure.
  return it == frame_first_seen_ms_.end() || now.ms() - it->second > limit;
}

bool PathScheduler::QuotaStarvedNow() const {
  int rate_bearing = 0;
  for (const PathSlot& slot : slots_) {
    if (slot.config.rate_kbps <= 0) {
      continue;
    }
    if (!slot.config.quota_bound) {
      return false;  // An unbound path exists: quota did not starve this.
    }
    ++rate_bearing;
  }
  return rate_bearing > 0;
}

void PathScheduler::DropStaleHead(Timestamp now) {
  if (queue_.empty() || !IsStale(queue_.front(), now)) {
    return;
  }
  const bool quota_starved = QuotaStarvedNow();
  const uint32_t frame = queue_.front().frame;
  size_t dropped = 0;
  for (auto it = queue_.begin(); it != queue_.end();) {
    if (it->frame == frame) {
      it = queue_.erase(it);
      ++dropped;
    } else {
      ++it;
    }
  }
  ++stats_.stale_frames_dropped;
  stats_.stale_packets_dropped += dropped;
  if (quota_starved) {
    stats_.quota_dropped_packets += dropped;
  }
}

bool PathScheduler::Emit(PathSlot& slot, QueuedPacket& packet, Timestamp now) {
  const PathFrameType type =
      packet.is_rtp ? PathFrameType::kRtp : PathFrameType::kParity;
  if (!callbacks_.send || !callbacks_.send(slot.config.id, type, packet.data)) {
    // The path refused the packet; the controller is told through the link
    // and will evict it. Keep the packet for another path.
    ++stats_.send_failures;
    slot.down_until_ms = (now + kPathDownRetry).ms();
    return false;
  }
  const size_t wire_bytes = packet.data.size() + kPathFrameHeaderSize;
  slot.credits -= wire_bytes;
  slot.last_media_ms = now.ms();
  // A path with a full bucket may take one larger packet and go into debt
  // (`PickSlot`). That burst is the only legitimate way a shaped path can
  // exceed its rate - here it is counted, per path and in total, so the
  // quota acceptance can read the over-sent bytes it allows for.
  if (slot.credits < 0) {
    slot.stats.quota_overage_bytes += wire_bytes;
    stats_.quota_overage_bytes += wire_bytes;
  }
  if (media_rate_cap_kbps_ > 0) {
    media_cap_credits_ = std::max(0.0, media_cap_credits_ - wire_bytes);
  }
  switch (packet.clazz) {
    case ScheduledClass::kMedia:
      if (!has_sent_media_) {
        first_media_ms_ = now.ms();
      }
      has_sent_media_ = true;
      ++slot.stats.media_packets;
      slot.stats.media_bytes += wire_bytes;
      ++stats_.media_packets;
      stats_.media_bytes += wire_bytes;
      break;
    case ScheduledClass::kParity:
      ++slot.stats.parity_packets;
      slot.stats.parity_bytes += wire_bytes;
      ++stats_.parity_packets;
      stats_.parity_bytes += wire_bytes;
      break;
    case ScheduledClass::kRetransmission:
      slot.stats.rtx_bytes += wire_bytes;
      ++stats_.rtx_packets;
      stats_.rtx_bytes += wire_bytes;
      break;
    default:
      break;
  }
  if (packet.is_rtp && callbacks_.on_rtp_sent) {
    callbacks_.on_rtp_sent(packet.options, wire_bytes);
  }
  return true;
}

bool PathScheduler::EmitPadding(PathSlot& slot, size_t bytes) {
  const std::vector<uint8_t> payload(bytes, 0);
  if (!callbacks_.send ||
      !callbacks_.send(slot.config.id, PathFrameType::kProbe, payload)) {
    ++stats_.send_failures;
    return false;
  }
  const size_t wire_bytes = bytes + kPathFrameHeaderSize;
  slot.credits -= wire_bytes;
  // Not charged against the aggregate media cap, see `Pump`.
  ++slot.stats.padding_packets;
  slot.stats.padding_bytes += wire_bytes;
  stats_.padding_bytes += wire_bytes;
  return true;
}

Timestamp PathScheduler::Pump(Timestamp now) {
  Refill(now);
  for (;;) {
    if (queue_.empty()) {
      break;
    }
    DropStaleHead(now);
    if (queue_.empty()) {
      break;
    }
    QueuedPacket& head = queue_.front();
    const size_t bytes = head.data.size() + kPathFrameHeaderSize;
    if (media_rate_cap_kbps_ > 0 && media_cap_credits_ < bytes) {
      break;
    }
    PathSlot* slot = nullptr;
    const int index = PickSlot(bytes, now.ms());
    if (index >= 0) {
      slot = &slots_[index];
    }
    if (!slot) {
      break;
    }
    QueuedPacket packet = std::move(queue_.front());
    queue_.pop_front();
    if (IsStale(packet, now)) {
      // Latest frames beat stale ones: an expired frame or retransmission
      // is dropped instead of taking wire time from the frames behind it.
      // Queued packets have no path yet, so the drop is attributed to the
      // quota only when every path that could have carried it is quota
      // bound - the same rule `DropStaleHead` uses.
      ++stats_.stale_packets_dropped;
      if (QuotaStarvedNow()) {
        ++stats_.quota_dropped_packets;
      }
      continue;
    }
    if (!Emit(*slot, packet, now)) {
      // The path refused the packet; the controller is told through the link
      // and will evict it. The slot is marked down, so the next round hands
      // the packet to another path. Once every path refused, PickSlot comes
      // back empty and the loop stops here.
      queue_.push_front(std::move(packet));
      continue;
    }
  }

  Timestamp next = Timestamp::PlusInfinity();
  if (!queue_.empty()) {
    const size_t bytes =
        queue_.front().data.size() + kPathFrameHeaderSize;
    // The wake time is when every constraint on the head packet lets go at
    // once: the aggregate cap has to have room for it and one path has to
    // have credit for it, so the slowest of them sets the clock. Taking the
    // fastest would wake early only to spin with nothing to send.
    int64_t wait_ms = 0;
    if (media_rate_cap_kbps_ > 0 && media_cap_credits_ < bytes) {
      wait_ms = std::max<int64_t>(
          wait_ms,
          static_cast<int64_t>(std::ceil(
              (bytes - media_cap_credits_) * 8.0 / media_rate_cap_kbps_)));
    }
    int64_t path_ready_ms = std::numeric_limits<int64_t>::max();
    bool any_path = false;
    for (const PathSlot& slot : slots_) {
      if (slot.config.rate_kbps <= 0) {
        continue;
      }
      any_path = true;
      const int64_t retry_ms =
          std::max<int64_t>(0, slot.down_until_ms - now.ms());
      const double deficit =
          std::max(0.0, std::min<double>(bytes, slot.bucket) - slot.credits);
      path_ready_ms = std::min(
          path_ready_ms,
          retry_ms + static_cast<int64_t>(std::ceil(
                         deficit * 8.0 / slot.config.rate_kbps)));
    }
    if (!any_path) {
      // No path is active; the controller will bring some back.
      path_ready_ms = kPathDownRetry.ms();
    }
    wait_ms = std::max(wait_ms, path_ready_ms);
    next = now + TimeDelta::Millis(std::max<int64_t>(0, wait_ms));
  }

  // Probing: a path with padding enabled keeps sending until its credit is
  // down to half the bucket, so media always has priority over probes.
  bool probing = false;
  for (PathSlot& slot : slots_) {
    if (!slot.config.padding || slot.config.rate_kbps <= 0 ||
        now.ms() < slot.down_until_ms) {
      continue;
    }
    probing = true;
    const size_t padding_bytes = config_.padding_packet_bytes;
    const double reserved =
        slot.last_media_ms >= 0 &&
                now.ms() - slot.last_media_ms <= kProbeIdleMediaGapMs
            ? slot.bucket / 2.0
            : 0.0;
    while (slot.credits - reserved >=
           static_cast<double>(padding_bytes + kPathFrameHeaderSize)) {
      // Probe padding is exempt from the aggregate media cap: a capacity
      // probe exists to push past the current estimate, and the cap is
      // set from that estimate. The path's own credit bucket still
      // bounds it, and a step lasts a few tens of milliseconds.
      if (!EmitPadding(slot, padding_bytes)) {
        break;
      }
    }
  }
  if (probing) {
    next = std::min(next, now + TimeDelta::Millis(config_.padding_interval_ms));
  }
  return next;
}

SchedulerStats PathScheduler::stats() const {
  SchedulerStats result = stats_;
  size_t queued_bytes = 0;
  result.queued_packets = queue_.size();
  for (const QueuedPacket& packet : queue_) {
    queued_bytes += packet.data.size() + kPathFrameHeaderSize;
  }
  result.queue_time_ms =
      TotalRateKbps() > 0 ? static_cast<int64_t>(queued_bytes * 8 / TotalRateKbps())
                          : (queued_bytes > 0 ? 10000 : 0);
  return result;
}

std::vector<SchedulerPathStats> PathScheduler::PathStats() const {
  std::vector<SchedulerPathStats> result;
  for (const PathSlot& slot : slots_) {
    result.push_back(slot.stats);
  }
  return result;
}

int PathScheduler::TotalRateKbps() const {
  int total = 0;
  for (const PathSlot& slot : slots_) {
    total += std::max(0, slot.config.rate_kbps);
  }
  return total;
}

}  // namespace multipath
}  // namespace webrtc
