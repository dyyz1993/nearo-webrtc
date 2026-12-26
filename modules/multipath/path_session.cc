/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_session.h"

#include <algorithm>
#include <utility>

#include "api/media_types.h"
#include "call/call.h"
#include "modules/rtp_rtcp/include/rtp_header_extension_map.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "rtc_base/checks.h"
#include "rtc_base/copy_on_write_buffer.h"
#include "rtc_base/logging.h"
#include "rtc_base/network/sent_packet.h"

namespace webrtc {
namespace multipath {
namespace {

constexpr TimeDelta kRtcpDedupeWindow = TimeDelta::Millis(400);
constexpr int64_t kQueuePushbackStartMs = 100;
constexpr double kQueueEwmaGain = 0.3;
constexpr TimeDelta kPathTick = TimeDelta::Millis(5);

uint64_t Fnv1a(std::span<const uint8_t> data) {
  uint64_t hash = 1469598103934665603ull;
  for (const uint8_t byte : data) {
    hash ^= byte;
    hash *= 1099511628211ull;
  }
  return hash;
}

int16_t SequenceDistance(uint16_t sequence, uint16_t reference) {
  return static_cast<int16_t>(static_cast<uint16_t>(sequence - reference));
}

PathScheduler::Config SchedulerConfig(const MultipathSessionConfig& config) {
  PathScheduler::Config scheduler = config.scheduler;
  scheduler.media_payload_type = config.send_media_payload_type;
  scheduler.rtx_payload_type = config.send_rtx_payload_type;
  scheduler.media_ssrc = config.send_media_ssrc;
  return scheduler;
}

}  // namespace

MultipathSession::MultipathSession(MultipathSessionConfig config)
    : config_(std::move(config)),
      link_(config_.link),
      controller_(config_.controller, config_.field_trials, this),
      scheduler_(
          SchedulerConfig(config_),
          PathScheduler::Callbacks{
              .send =
                  [this](const std::string& path_id, PathFrameType type,
                         std::span<const uint8_t> payload) {
                    return SendOnPath(path_id, type, payload);
                  },
              .on_rtp_sent = [this](const PacketOptions& options,
                                    size_t size) {
                if (config_.call == nullptr) {
                  return;
                }
                PacketInfo info;
                info.included_in_feedback = options.included_in_feedback;
                info.included_in_allocation = options.included_in_allocation;
                info.is_media = options.is_media;
                info.packet_size_bytes = size;
                info.packet_type = PacketType::kData;
                config_.call->OnSentPacket(
                    SentPacketInfo(options.packet_id,
                                   config_.clock->CurrentTime().ms(), info));
              }}),
      reassembler_(
          config_.reassembler,
          [this](std::span<const uint8_t> rtp, Timestamp arrival,
                 bool recovered) {
            DeliverRtp(rtp, arrival, recovered);
          }),
      network_controller_factory_() {
  network_controller_factory_.set_rate_source(this);
  // The dead gap watchdog: rate limited key frame rescue. The reassembler
  // fires on its pump, in the middle of datagram handling; what we do
  // about it has to survive that context.
  reassembler_.set_dead_gap_callback(
      [this](uint32_t sequence, Timestamp now) { OnDeadGap(sequence, now); });
  RTC_DCHECK(config_.queue);
  RTC_DCHECK(config_.clock);
  RTC_DCHECK(link_);
}

MultipathSession::~MultipathSession() {
  RTC_DCHECK(config_.queue->IsCurrent());
  control_task_.Stop();
}

auto MultipathSession::Path(const std::string& path_id) -> PathState& {
  return paths_[path_id];
}

// webrtc::Transport -------------------------------------------------------

bool MultipathSession::SendRtp(std::span<const uint8_t> packet,
                               const PacketOptions& options) {
  RTC_DCHECK(config_.queue->IsCurrent());
  if (stopped_) {
    return false;
  }
  const Timestamp now = config_.clock->CurrentTime();
  scheduler_.EnqueueRtp(packet, options, now);
  Pump(now);
  return true;
}

bool MultipathSession::SendRtcp(std::span<const uint8_t> packet,
                                const PacketOptions& options) {
  RTC_DCHECK(config_.queue->IsCurrent());
  if (stopped_) {
    return false;
  }
  const Timestamp now = config_.clock->CurrentTime();
  // RTCP that leaves this endpoint is this endpoint's receive side talking:
  // picture loss requests say the local decoder cannot keep the picture
  // whole, which is the one thing the wire counters cannot see.
  CountPictureLoss(packet, now);
  scheduler_.EnqueueRtcp(packet, now);
  // RTCP leaves at once; without a pump it would wait for the next tick.
  Pump(now);
  return true;
}

void MultipathSession::CountPictureLoss(std::span<const uint8_t> packet,
                                        Timestamp now) {
  // Walk the RTCP compound. Each packet: version/P/FMT in byte 0, packet
  // type in byte 1, length in 32 bit words minus one in bytes 2..3.
  size_t offset = 0;
  while (offset + 4 <= packet.size()) {
    const uint8_t first = packet[offset];
    const uint8_t type = packet[offset + 1];
    const size_t words =
        (static_cast<size_t>(packet[offset + 2]) << 8) + packet[offset + 3];
    const size_t size = (words + 1) * 4;
    if ((first >> 6) != 2 || size == 0 || offset + size > packet.size()) {
      return;  // Not a compound anyone can parse; stop counting here.
    }
    // PSFB (206) FMT 1 is PLI, FMT 4 is FIR: both mean the decoder lost
    // the picture and wants a key frame.
    if (type == 206) {
      const uint8_t fmt = first & 0x1F;
      if (fmt == 1 || fmt == 4) {
        ++pli_count_;
        pli_times_.push_back(now);
      }
    }
    offset += size;
  }
}

void MultipathSession::CountRtcpFeedback(std::span<const uint8_t> packet) {
  size_t offset = 0;
  while (offset + 4 <= packet.size()) {
    const uint8_t first = packet[offset];
    const uint8_t type = packet[offset + 1];
    const size_t words =
        (static_cast<size_t>(packet[offset + 2]) << 8) + packet[offset + 3];
    const size_t size = (words + 1) * 4;
    if ((first >> 6) != 2 || size == 0 || offset + size > packet.size()) {
      return;
    }
    if (type == 205 && (first & 0x1F) == 1) {
      ++nack_received_;
    } else if (type == 206 && (first & 0x1F) == 1) {
      ++pli_received_;
    }
    offset += size;
  }
}

uint64_t MultipathSession::PictureLossWindow(Timestamp now) {
  while (!pli_times_.empty() &&
         (now - pli_times_.front()).ms() > kReceiveHealthWindowMs) {
    pli_times_.pop_front();
  }
  return pli_times_.size();
}

void MultipathSession::OnRenderedFrames(uint64_t cumulative_rendered,
                                        Timestamp now) {
  RTC_DCHECK(config_.queue->IsCurrent());
  if (have_render_feed_ && cumulative_rendered < rendered_since_) {
    return;  // The app restarted its counter; the past is no evidence.
  }
  have_render_feed_ = true;
  rendered_since_ = cumulative_rendered;
  decode_health_.push_back(
      {now.ms(), reassembler_.stats().frames_released, cumulative_rendered});
  while (!decode_health_.empty() &&
         now.ms() - decode_health_.front().time_ms >
             kReceiveHealthWindowMs) {
    decode_health_.pop_front();
  }
}

double MultipathSession::DecodeHealthRatio(Timestamp now) {
  if (!have_render_feed_) {
    return -1.0;
  }
  while (!decode_health_.empty() &&
         now.ms() - decode_health_.front().time_ms >
             kReceiveHealthWindowMs) {
    decode_health_.pop_front();
  }
  if (decode_health_.size() < 2) {
    return -1.0;
  }
  const uint64_t released =
      decode_health_.back().released - decode_health_.front().released;
  const uint64_t rendered =
      decode_health_.back().rendered - decode_health_.front().rendered;
  if (released <= 2) {
    // Nothing (or almost nothing) was released in the window: a quiet or
    // restarting stream judges neither health nor sickness.
    return -1.0;
  }
  return std::clamp(static_cast<double>(rendered) / static_cast<double>(released),
                    0.0, 1.0);
}

// Session control ---------------------------------------------------------

void MultipathSession::AddCandidatePath(const std::string& path_id,
                                        bool is_direct) {
  RTC_DCHECK(config_.queue->IsCurrent());
  Path(path_id);
  controller_.AddCandidate(path_id, is_direct);
}

void MultipathSession::SetPathQuota(const std::string& path_id,
                                    int quota_kbps) {
  RTC_DCHECK(config_.queue->IsCurrent());
  controller_.SetPathQuota(path_id, quota_kbps);
  UpdateSnapshot();
}

void MultipathSession::SetTotalQuotaKbps(int quota_kbps) {
  RTC_DCHECK(config_.queue->IsCurrent());
  controller_.SetTotalQuotaKbps(quota_kbps);
  UpdateSnapshot();
}

void MultipathSession::RetirePath(const std::string& path_id) {
  RTC_DCHECK(config_.queue->IsCurrent());
  controller_.RetirePath(path_id, config_.clock->CurrentTime());
  ApplyControllerOutput();
  UpdateSnapshot();
}

// PathPool::Sink -----------------------------------------------------------

bool MultipathSession::HasPath(const std::string& path_id) const {
  RTC_DCHECK(config_.queue->IsCurrent());
  return paths_.count(path_id) > 0;
}

void MultipathSession::AddLeasedCandidate(const LeasedPath& path) {
  RTC_DCHECK(config_.queue->IsCurrent());
  // The controller holds one direct candidate (the "direct path first"
  // rule keys on it). A lease that carries a second direct path is added
  // as an ordinary candidate: the path is usable either way, it only
  // loses the direct first priority.
  bool has_direct = false;
  for (const PathSnapshot& snapshot : controller_.Snapshots()) {
    if (snapshot.is_direct) {
      has_direct = true;
      break;
    }
  }
  const bool is_direct =
      path.kind == LeasePathKind::kDirect && !has_direct;
  Path(path.path_id);
  controller_.AddCandidate(path.path_id, is_direct);
  controller_.SetPathQuota(path.path_id, path.quota_kbps);
  controller_.StartPath(path.path_id, config_.clock->CurrentTime());
  ApplyControllerOutput();
  UpdateSnapshot();
}

void MultipathSession::ReviveLeasedCandidate(const LeasedPath& path) {
  RTC_DCHECK(config_.queue->IsCurrent());
  controller_.RevivePath(path.path_id, path.quota_kbps);
  controller_.SetPathQuota(path.path_id, path.quota_kbps);
  controller_.StartPath(path.path_id, config_.clock->CurrentTime());
  ApplyControllerOutput();
  UpdateSnapshot();
}

std::optional<UsageReport> MultipathSession::CollectUsage(
    int64_t window_ms) {
  RTC_DCHECK(config_.queue->IsCurrent());
  const std::vector<PathSnapshot> snapshots = controller_.Snapshots();
  const std::vector<SchedulerPathStats> scheduler_paths =
      scheduler_.PathStats();
  std::map<std::string, uint64_t> overage_by_id;
  for (const SchedulerPathStats& stats : scheduler_paths) {
    overage_by_id[stats.id] = stats.quota_overage_bytes;
  }
  std::vector<UsageCounters> current;
  current.reserve(snapshots.size());
  for (const PathSnapshot& snapshot : snapshots) {
    UsageCounters counters;
    counters.path_id = snapshot.id;
    const auto wire = paths_.find(snapshot.id);
    if (wire != paths_.end()) {
      counters.tx_bytes = wire->second.tx_bytes;
      counters.rx_bytes = wire->second.rx_bytes;
    }
    // Outbound loss as the peer reported it: its receive accounting of
    // what we sent on this path. `wire.lost_packets` is the other
    // direction - what we received - and is the peer's usage to report.
    counters.report_expected = snapshot.report_expected;
    counters.report_received = snapshot.report_received;
    counters.evictions = snapshot.evictions;
    counters.eviction_reason = snapshot.last_evict_reason;
    const auto overage = overage_by_id.find(snapshot.id);
    if (overage != overage_by_id.end()) {
      counters.quota_overage_bytes = overage->second;
    }
    current.push_back(counters);
  }
  return usage_tracker_.TakeWindow(
      window_ms, current, scheduler_.stats().quota_dropped_packets);
}

void MultipathSession::Start() {
  RTC_DCHECK(config_.queue->IsCurrent());
  RTC_DCHECK(!started_);
  BeginControl();
  // Path state transitions (handshake steps, probe steps) have to happen
  // on time, so they run every few milliseconds. The full control pass,
  // with selection and rate control, runs every `control_interval_ms`.
  const int ticks_per_control = std::max<int>(
      1, config_.control_interval_ms / static_cast<int>(kPathTick.ms()));
  control_task_ = RepeatingTaskHandle::Start(
      config_.queue,
      [this, ticks = 0, ticks_per_control]() mutable -> TimeDelta {
        const Timestamp now = config_.clock->CurrentTime();
        controller_.FastTick(now);
        if (++ticks >= ticks_per_control) {
          ticks = 0;
          ControlTick();
        } else {
          ApplyControllerOutput();
          MaintainControlInput(now);
          Pump(now);
          UpdateSnapshot();
        }
        return kPathTick;
      },
      TaskQueueBase::DelayPrecision::kLow, config_.clock);
}

void MultipathSession::BeginControl() {
  started_ = true;
  const Timestamp now = config_.clock->CurrentTime();
  session_epoch_us_ = now.us();
  connect_start_ = now;
  controller_.Start(now);
  ApplyControllerOutput();
  UpdateSnapshot();
}

void MultipathSession::TickForTest() {
  // Test seam: runs one control pass of the session under the caller's
  // clock, so a test can drive the periodic work of a session that was
  // never `Start()`ed (whose repeating task would need a real queue and
  // real time). Not used by production.
  RTC_DCHECK(config_.queue->IsCurrent());
  if (!started_) {
    BeginControl();
  }
  ControlTick();
}

void MultipathSession::Stop() {
  RTC_DCHECK(config_.queue->IsCurrent());
  control_task_.Stop();
  stopped_ = true;
}

// Sending on paths --------------------------------------------------------

bool MultipathSession::SendOnPath(const std::string& path_id,
                                  PathFrameType type,
                                  std::span<const uint8_t> payload) {
  if (stopped_) {
    return false;
  }
  PathState& path = Path(path_id);
  PathFrameHeader header;
  header.type = type;
  header.path_seq = path.next_seq++;
  header.session_id = config_.session_id;
  Buffer frame;
  WritePathFrameHeader(header, payload, &frame);
  if (!link_->SendDatagram(path_id, frame)) {
    return false;
  }
  const Timestamp now = config_.clock->CurrentTime();
  ++path.tx_packets;
  path.tx_bytes += frame.size();
  if (type == PathFrameType::kProbe) {
    controller_.OnProbeSent(path_id, frame.size(), now);
  } else {
    controller_.OnSent(path_id, frame.size(), now);
  }
  return true;
}

size_t MultipathSession::SendRedundant(PathFrameType type,
                                       std::span<const uint8_t> payload) {
  const size_t copies =
      std::max<size_t>(1, static_cast<size_t>(config_.scheduler.control_redundancy));
  size_t sent = 0;
  for (const std::string& id : scheduler_.RankedControlPaths(copies)) {
    if (SendOnPath(id, type, payload)) {
      ++sent;
    }
  }
  return sent;
}

void MultipathSession::SendHandshake(const std::string& path_id,
                                     uint8_t step,
                                     uint8_t total_steps) {
  HandshakeMessage message;
  message.session_epoch_us = static_cast<uint64_t>(session_epoch_us_);
  message.step = step;
  message.total_steps = total_steps;
  Buffer payload;
  WriteHandshake(message, &payload);
  // Two copies: one in five packets is lost at the acceptance loss rate,
  // and a lost handshake message would cost a retry timeout.
  SendOnPath(path_id, PathFrameType::kHandshake, payload);
  SendOnPath(path_id, PathFrameType::kHandshake, payload);
}

void MultipathSession::SendPingsAndReports(Timestamp now) {
  const std::vector<SchedulerPath> scheduler_paths =
      controller_.SchedulerPaths(now);
  for (const SchedulerPath& scheduler_path : scheduler_paths) {
    PathState& path = Path(scheduler_path.id);
    // Round trip probes: the per path delay detector is fed from them.
    if (now.ms() >= path.next_ping_ms) {
      PingMessage ping;
      ping.seq = ++ping_sequence_;
      ping.send_time_us = now.us();
      Buffer payload;
      WritePing(ping, &payload);
      SendOnPath(scheduler_path.id, PathFrameType::kPing, payload);
      path.next_ping_ms =
          now.ms() + (scheduler_path.rate_kbps > 0
                          ? config_.ping_interval_ms
                          : config_.ping_interval_idle_ms);
    }
    // Receive accounting of what the peer sent on this path.
    if (path.rx_started && now.ms() >= path.next_report_ms) {
      PathReportMessage report;
      report.first_seq = path.first_seq;
      report.expected = path.expected;
      report.received = path.received;
      report.received_bytes = path.rx_bytes;
      report.probe_bytes = path.rx_probe_bytes;
      report.report_time_us = now.us();
      Buffer payload;
      WriteReport(report, &payload);
      SendOnPath(scheduler_path.id, PathFrameType::kReport, payload);
      // Frame health rides next to the report, on the same schedule. The
      // endpoint that receives the media has the real numbers; the
      // sender's own reassembler never releases a frame, so its messages
      // carry an empty window, which the peer reads as no evidence.
      const ReassemblerStats counters = reassembler_.stats();
      const ReceiveHealthStats health = reassembler_.Health(now);
      FrameHealthMessage message;
      message.frames_released = counters.frames_released;
      message.frames_complete = counters.frames_complete;
      message.frames_repaired = counters.frames_repaired;
      message.frames_incomplete = counters.frames_incomplete;
      message.incomplete_run = health.incomplete_run;
      message.health_per_mille =
          static_cast<uint16_t>(std::clamp(
              static_cast<int>(health.health_share * 1000.0 + 0.5), 0, 1000));
      message.window_frames = static_cast<uint16_t>(
          std::min<uint32_t>(health.window_frames, 0xFFFFu));
      message.incomplete_window = static_cast<uint16_t>(
          std::min<uint32_t>(health.window_incomplete, 0xFFFFu));
      message.delay_min_ms = health.delay_min_ms;
      message.delay_max_ms = health.delay_max_ms;
      message.pli_window = static_cast<uint16_t>(
          std::min<uint64_t>(PictureLossWindow(now), 0xFFFFu));
      const double decode_ratio = DecodeHealthRatio(now);
      message.decode_per_mille =
          decode_ratio < 0
              ? 0xFFFFu
              : static_cast<uint16_t>(
                    std::clamp(static_cast<int>(decode_ratio * 1000.0 + 0.5),
                               0, 1000));
      message.report_time_us = now.us();
      Buffer health_payload;
      WriteFrameHealth(message, &health_payload);
      SendOnPath(scheduler_path.id, PathFrameType::kHealth, health_payload);
      path.next_report_ms = now.ms() + config_.report_interval_ms;
    }
  }
  // Forget RTCP packets that are too old to still see a duplicate of.
  for (auto it = rtcp_seen_.begin(); it != rtcp_seen_.end();) {
    if (now.ms() - it->second > kRtcpDedupeWindow.ms()) {
      it = rtcp_seen_.erase(it);
    } else {
      ++it;
    }
  }
}

// Control input channel ---------------------------------------------------

void MultipathSession::SendControlInput(std::span<const uint8_t> body) {
  RTC_DCHECK(config_.queue->IsCurrent());
  if (stopped_) {
    return;
  }
  const Timestamp now = config_.clock->CurrentTime();
  PendingInput pending;
  pending.sequence = ++input_sequence_;
  WriteInput(pending.sequence, now.us(), body, &pending.payload);
  pending.send_time_ms = now.ms();
  pending.last_send_ms = now.ms();
  ++input_stats_.sent;
  input_stats_.copies += SendRedundant(PathFrameType::kInput, pending.payload);
  pending_input_.push_back(std::move(pending));
}

void MultipathSession::SetControlInputReceiver(ControlInputReceiver* receiver) {
  RTC_DCHECK(config_.queue->IsCurrent());
  input_receiver_ = receiver;
}

void MultipathSession::MaintainControlInput(Timestamp now) {
  for (auto it = pending_input_.begin(); it != pending_input_.end();) {
    const int64_t age_ms = now.ms() - it->send_time_ms;
    if (age_ms > config_.input_lifetime_ms) {
      // Nobody confirmed it in time; a later input supersedes it anyway.
      ++input_stats_.expired;
      it = pending_input_.erase(it);
      continue;
    }
    if (now.ms() - it->last_send_ms >= config_.input_retry_ms) {
      input_stats_.copies +=
          SendRedundant(PathFrameType::kInput, it->payload);
      it->last_send_ms = now.ms();
    }
    ++it;
  }
}

void MultipathSession::OnInput(const std::string& /*path_id*/,
                               std::span<const uint8_t> payload,
                               Timestamp arrival) {
  InputMessage message;
  std::span<const uint8_t> body;
  if (!ParseInput(payload, &message, &body)) {
    return;
  }
  Buffer ack;
  WriteInputAck(message.seq, &ack);
  SendRedundant(PathFrameType::kInputAck, ack);

  // Redundant copies and ARQ repeats arrive as duplicates.
  bool duplicate = false;
  if (!rx_input_started_) {
    rx_input_started_ = true;
    rx_input_highest_ = message.seq;
    rx_input_bitmap_ = 0;
  } else {
    const int16_t diff = SequenceDistance(message.seq, rx_input_highest_);
    if (diff > 0) {
      rx_input_bitmap_ =
          diff > 64 ? 0
                    : (rx_input_bitmap_ << diff) | (1ull << (diff - 1));
      rx_input_highest_ = message.seq;
    } else if (diff == 0) {
      duplicate = true;
    } else {
      const int back = -static_cast<int>(diff);
      if (back >= 64) {
        duplicate = true;
      } else {
        const uint64_t bit = 1ull << (back - 1);
        if (rx_input_bitmap_ & bit) {
          duplicate = true;
        } else {
          rx_input_bitmap_ |= bit;
        }
      }
    }
  }
  if (duplicate) {
    ++input_stats_.duplicates;
    return;
  }
  ++input_stats_.received;
  const Timestamp send_time = Timestamp::Micros(message.send_time_us);
  if (arrival >= send_time) {
    const int64_t latency_ms = (arrival - send_time).ms();
    input_stats_.latency_sum_ms += latency_ms;
    input_stats_.latency_max_ms =
        std::max(input_stats_.latency_max_ms, latency_ms);
    MutexLock lock(&stats_mutex_);
    input_latency_ms_.push_back(latency_ms);
  }
  if (input_receiver_ != nullptr) {
    input_receiver_->OnControlInput(body, send_time, arrival);
  }
}

void MultipathSession::OnInputAck(std::span<const uint8_t> payload) {
  uint32_t sequence = 0;
  if (!ParseInputAck(payload, &sequence)) {
    return;
  }
  for (auto it = pending_input_.begin(); it != pending_input_.end(); ++it) {
    if (it->sequence == sequence) {
      ++input_stats_.acked;
      pending_input_.erase(it);
      return;
    }
  }
}

std::vector<int64_t> MultipathSession::TakeInputLatencySamples() {
  MutexLock lock(&stats_mutex_);
  std::vector<int64_t> samples;
  std::swap(samples, input_latency_ms_);
  return samples;
}

// Receiving ----------------------------------------------------------------

void MultipathSession::OnDatagram(const std::string& path_id,
                                  std::span<const uint8_t> datagram) {
  RTC_DCHECK(config_.queue->IsCurrent());
  if (stopped_) {
    return;
  }
  const Timestamp now = config_.clock->CurrentTime();
  PathFrameHeader header;
  std::span<const uint8_t> payload;
  if (!ParsePathFrameHeader(datagram, &header, &payload)) {
    return;
  }
  if (peer_session_id_.has_value()) {
    if (*peer_session_id_ != header.session_id) {
      return;  // Another session's packets on the same path.
    }
  } else if (header.type == PathFrameType::kHandshake) {
    peer_session_id_ = header.session_id;
  } else {
    return;  // Nothing is known about the peer yet.
  }

  // Receive accounting: within one path packets keep their order, so a
  // sequence number below the highest one that never arrived is lost.
  PathState& path = Path(path_id);
  bool duplicate = false;
  if (!path.rx_started) {
    path.rx_started = true;
    path.first_seq = header.path_seq;
    path.highest_seq = header.path_seq;
    path.expected = 1;
    path.received = 1;
    path.bitmap = 0;
  } else {
    const int16_t diff = SequenceDistance(header.path_seq, path.highest_seq);
    if (diff > 0) {
      path.expected += static_cast<uint32_t>(diff);
      // Bit k stands for "highest - 1 - k arrived".
      path.bitmap =
          diff > 64 ? 0
                    : (path.bitmap << diff) | (1ull << (diff - 1));
      path.highest_seq = header.path_seq;
      ++path.received;
    } else if (diff == 0) {
      duplicate = true;
    } else {
      const int back = -static_cast<int>(diff);
      if (back >= 64) {
        duplicate = true;
      } else if (back >= static_cast<int>(path.expected)) {
        // A packet older than the first one ever seen on this path:
        // sequence numbers are handed out in send order, and link jitter
        // can hand two neighbors over in the other order, so the window can
        // start one packet late. Widen the window down to cover it.
        // Counting the packet without widening `expected` would break
        // received <= expected, and the peer rejects reports that break
        // that invariant.
        path.expected += static_cast<uint32_t>(back + 1 - path.expected);
        path.first_seq = static_cast<uint16_t>(header.path_seq);
        ++path.received;
      } else {
        const uint64_t bit = 1ull << (back - 1);
        if (path.bitmap & bit) {
          duplicate = true;
        } else {
          path.bitmap |= bit;
          ++path.received;
        }
      }
    }
    // The bitmap forgets positions after a long jump, and a packet that
    // fills such a forgotten hole must not push `received` past `expected`
    // - the peer would have to reject every later report on this path.
    path.received = std::min(path.received, path.expected);
  }
  if (duplicate) {
    return;
  }
  path.rx_bytes += datagram.size();
  if (header.type == PathFrameType::kProbe) {
    path.rx_probe_bytes += datagram.size();
  }

  switch (header.type) {
    case PathFrameType::kHandshake:
      OnHandshakeReceived(path_id, payload);
      break;
    case PathFrameType::kHandshakeAck:
      OnHandshakeAcknowledged(path_id, payload, now);
      break;
    case PathFrameType::kPing: {
      PingMessage ping;
      if (ParsePing(payload, &ping)) {
        PingEchoMessage echo;
        echo.seq = ping.seq;
        echo.send_time_us = ping.send_time_us;
        echo.recv_time_us = now.us();
        Buffer echoed;
        WritePingEcho(echo, &echoed);
        SendOnPath(path_id, PathFrameType::kPingEcho, echoed);
      }
      break;
    }
    case PathFrameType::kPingEcho: {
      PingEchoMessage echo;
      if (ParsePingEcho(payload, &echo)) {
        controller_.OnPingEcho(path_id, echo, now);
      }
      break;
    }
    case PathFrameType::kReport: {
      PathReportMessage report;
      if (ParseReport(payload, &report)) {
        controller_.OnReport(path_id, report, now);
      }
      break;
    }
    case PathFrameType::kHealth: {
      FrameHealthMessage message;
      if (ParseFrameHealth(payload, &message)) {
        controller_.OnFrameHealth(message, now);
      }
      break;
    }
    case PathFrameType::kParity:
      reassembler_.OnParity(payload, now);
      break;
    case PathFrameType::kRtp:
      if (payload.size() >= 12 && (payload[1] & 0x7F) == config_.receive_media_payload_type) {
        reassembler_.OnMediaPacket(payload, now);
      } else {
        // A retransmission carries the original sequence number in its
        // first two payload bytes - the payload, not the packet: the RTP
        // header in front of it is 12 bytes plus CSRCs plus any
        // extensions. The receiver only needs the retransmission when the
        // sequence was released as a hole or has not been released at
        // all; otherwise it is a duplicate of bytes the receiver already
        // has, and duplicates make its frame id accounting wander.
        size_t payload_offset = 12;
        if (payload.size() >= 12) {
          const size_t csrc = 4 * (payload[0] & 0x0F);
          payload_offset += csrc;
          if ((payload[0] & 0x10) != 0 &&
              payload.size() >= payload_offset + 4) {
            const size_t extension_words =
                (static_cast<size_t>(payload[payload_offset + 2]) << 8) |
                payload[payload_offset + 3];
            payload_offset += 4 + 4 * extension_words;
          }
        }
        if (payload.size() >= payload_offset + 2) {
          const uint16_t original_seq =
              static_cast<uint16_t>((payload[payload_offset] << 8) |
                                    payload[payload_offset + 1]);
          const bool needed = reassembler_.RtxStillNeeded(original_seq);
          if (needed) {
            reassembler_.OnRtxFilled(original_seq);
            reassembler_.OnOtherRtp(payload, now);
          }
        } else {
          reassembler_.OnOtherRtp(payload, now);
        }
      }
      break;
    case PathFrameType::kRtcp: {
      // Sent twice on purpose; the second copy adds nothing.
      const uint64_t hash = Fnv1a(payload);
      if (rtcp_seen_.emplace(hash, now.ms()).second) {
        ++rtcp_received_;
        // Count the feedback kinds we received, before the dedupe of the
        // next layer: NACKs and key frame requests that arrive (or stop
        // arriving) explain what the receiver's repair path is doing.
        CountRtcpFeedback(payload);
        if (config_.receiver != nullptr) {
          config_.receiver->DeliverRtcpPacket(
              CopyOnWriteBuffer(payload.data(), payload.size()));
        }
      } else {
        ++rtcp_duplicates_;
      }
      break;
    }
    case PathFrameType::kInput:
      OnInput(path_id, payload, now);
      break;
    case PathFrameType::kInputAck:
      OnInputAck(payload);
      break;
    case PathFrameType::kProbe:
      break;
  }
  Pump(now);
}

void MultipathSession::OnHandshakeReceived(const std::string& path_id,
                                           std::span<const uint8_t> payload) {
  HandshakeMessage message;
  if (!ParseHandshake(payload, &message)) {
    return;
  }
  PathState& path = Path(path_id);
  if (message.step == 0) {
    // A handshake starts over: the peer was evicted or failed and is
    // measuring this path again. Its earlier steps mean nothing now.
    path.handshake_acked_step = 0;
  } else if (path.handshake_ack_sent &&
             message.step < path.handshake_acked_step) {
    return;  // A late duplicate of a step that was acknowledged already.
  }
  path.handshake_ack_sent = true;
  path.handshake_acked_step = message.step;
  // The ack is the same message back; a retry of the step gets a second ack.
  SendOnPath(path_id, PathFrameType::kHandshakeAck, payload);
  SendOnPath(path_id, PathFrameType::kHandshakeAck, payload);
}

void MultipathSession::OnHandshakeAcknowledged(const std::string& path_id,
                                               std::span<const uint8_t> payload,
                                               Timestamp now) {
  HandshakeMessage message;
  if (!ParseHandshake(payload, &message) ||
      message.session_epoch_us != static_cast<uint64_t>(session_epoch_us_)) {
    return;
  }
  controller_.OnHandshakeAck(path_id, message, now);
  // A finished handshake starts a capacity probe right away.
  ApplyControllerOutput();
}

void MultipathSession::DeliverRtp(std::span<const uint8_t> rtp,
                                  Timestamp arrival,
                                  bool recovered) {
  if (config_.receiver == nullptr) {
    return;
  }
  RtpPacketReceived packet(config_.rtp_extensions, arrival);
  packet.set_payload_type_frequency(kVideoPayloadTypeFrequency);
  packet.set_recovered(recovered);
  if (!packet.Parse(CopyOnWriteBuffer(rtp.data(), rtp.size()))) {
    return;
  }
  config_.receiver->DeliverRtpPacket(
      MediaType::VIDEO, std::move(packet),
      [](const RtpPacketReceived&) { return false; });
}

// Control pass --------------------------------------------------------------

TimeDelta MultipathSession::DeadGapWait(Timestamp now) const {
  // A gap the RTX path can still fill is not a dead one: wait two of the
  // fastest round trips the active set has - the retransmission round and
  // its retry - plus a margin for the pacer and the jitter of the slower
  // paths.
  const int min_rtt_ms = controller_.MinActiveRttMs();
  return TimeDelta::Millis(
      2 * std::max(min_rtt_ms, config_.controller.default_rtt_ms) + 200);
}

void MultipathSession::OnDeadGap(uint32_t /*sequence*/, Timestamp now) {
  if (now < next_keyframe_request_at_) {
    return;  // One rescue per watchdog window; the others add nothing.
  }
  next_keyframe_request_at_ = now + DeadGapWait(now);
  ++keyframe_requests_sent_;
  RTC_LOG(LS_WARNING) << "SESSION dead gap t=" << now.ms()
                      << "ms: RTX did not fill a released gap, asking for a"
                      << " key frame";
  if (config_.request_key_frame) {
    config_.request_key_frame();
  }
}

void MultipathSession::ApplyControllerOutput() {
  const Timestamp now = config_.clock->CurrentTime();
  scheduler_.SetPaths(controller_.SchedulerPaths(now));
  scheduler_.SetErasureLoss(controller_.ErasureLoss());
  scheduler_.SetMediaRateCapKbps(controller_.MediaRateCapKbps());
  // A missing packet is only loss once every path of the active set had
  // its chance to deliver it; the reordering repair below that spread
  // would hand the RTP stack holes that parity then has to fill.
  reassembler_.set_straggler_grace_ms(controller_.StragglerGraceMs());
  // The dead gap watchdog follows the fastest round trip of the set: a gap
  // RTX still had the chance to fill is not a dead one.
  reassembler_.set_dead_gap_timeout_ms(DeadGapWait(now).ms());
}

void MultipathSession::ControlTick() {
  const Timestamp now = config_.clock->CurrentTime();
  SendPingsAndReports(now);
  const SchedulerStats counters = scheduler_.stats();
  controller_.OnSchedulerCounters(
      counters.media_bytes, counters.parity_bytes,
      counters.rtx_bytes, counters.padding_bytes, now);
  controller_.Tick(now);
  ApplyControllerOutput();
  queue_time_ewma_ms_ =
      kQueueEwmaGain * counters.queue_time_ms +
      (1.0 - kQueueEwmaGain) * queue_time_ewma_ms_;
  MaintainControlInput(now);
  Pump(now);
  UpdateSnapshot();
}

void MultipathSession::Pump(Timestamp now) {
  if (stopped_) {
    return;  // Stop() left a posted pump pending; it has no work to do.
  }
  pump_posted_ = false;
  Timestamp next = scheduler_.Pump(now);
  const Timestamp reassemble_by = reassembler_.Pump(now);
  if (reassemble_by.IsFinite() &&
      (!next.IsFinite() || reassemble_by < next)) {
    next = reassemble_by;
  }
  if (next.IsFinite()) {
    SchedulePump(next, now);
  }
}

void MultipathSession::SchedulePump(Timestamp next, Timestamp now) {
  if (stopped_ || pump_posted_) {
    return;
  }
  pump_posted_ = true;
  config_.queue->PostDelayedTask(
      SafeTask(safety_.flag(),
               [this] { Pump(config_.clock->CurrentTime()); }),
      next > now ? next - now : TimeDelta::Zero());
}

// Rates and statistics ------------------------------------------------------

int MultipathSession::EncoderTargetKbps() const {
  if (!config_.queue->IsCurrent()) {
    MutexLock lock(&stats_mutex_);
    return stats_.encoder_target_kbps;
  }
  if (!controller_.MediaReady()) {
    return 0;
  }
  int target = controller_.EncoderTargetKbps();
  // Queue pushback: when video piles up faster than the paths take it the
  // encoder is told right away, long before a frame has to be dropped.
  if (queue_time_ewma_ms_ > kQueuePushbackStartMs) {
    target = static_cast<int>(target * kQueuePushbackStartMs / queue_time_ewma_ms_);
  }
  return std::max(config_.controller.path_rate_floor_kbps, target);
}

int MultipathSession::AggregateRateKbps() const {
  if (!config_.queue->IsCurrent()) {
    MutexLock lock(&stats_mutex_);
    return stats_.aggregate_rate_kbps;
  }
  return controller_.AggregateRateKbps();
}

double MultipathSession::LossRatio() const {
  MutexLock lock(&stats_mutex_);
  return stats_.path_loss;
}

TimeDelta MultipathSession::RoundTripTime() const {
  MutexLock lock(&stats_mutex_);
  return stats_.round_trip_time;
}

void MultipathSession::UpdateSnapshot() {
  RTC_DCHECK(config_.queue->IsCurrent());
  const Timestamp now = config_.clock->CurrentTime();
  SessionStats snapshot;
  snapshot.paths = controller_.Snapshots();
  double loss_weighted = 0;
  int loss_weight = 0;
  int min_rtt_ms = 0;
  for (const PathSnapshot& path : snapshot.paths) {
    if (!path.active || path.rate_kbps <= 0) {
      continue;
    }
    loss_weighted += path.loss_ratio * path.rate_kbps;
    loss_weight += path.rate_kbps;
    if (min_rtt_ms == 0 || path.rtt_ms < min_rtt_ms) {
      min_rtt_ms = path.rtt_ms;
    }
  }
  snapshot.path_loss = loss_weight > 0 ? loss_weighted / loss_weight : 0;
  snapshot.round_trip_time = TimeDelta::Millis(min_rtt_ms);
  for (const auto& [id, path] : paths_) {
    PathWireStats wire;
    wire.id = id;
    wire.tx_packets = path.tx_packets;
    wire.tx_bytes = path.tx_bytes;
    wire.rx_packets = path.received;
    wire.rx_bytes = path.rx_bytes;
    wire.expected_packets = path.expected;
    wire.lost_packets = path.expected > path.received
                            ? path.expected - path.received
                            : 0;
    snapshot.wire.push_back(wire);
  }
  snapshot.scheduler = scheduler_.stats();
  snapshot.reassembler = reassembler_.stats();
  snapshot.receive_health = reassembler_.Health(now);
  snapshot.picture_loss_requests = pli_count_;
  snapshot.picture_loss_window = static_cast<uint32_t>(PictureLossWindow(now));
  snapshot.decode_health_ratio = DecodeHealthRatio(now);
  snapshot.aggregate_rate_kbps = controller_.AggregateRateKbps();
  snapshot.encoder_target_kbps = EncoderTargetKbps();
  snapshot.media_rate_cap_kbps = controller_.MediaRateCapKbps();
  snapshot.quality = controller_.quality().target();
  snapshot.policy_budget_kbps = controller_.quality().filtered_budget_kbps();
  snapshot.policy_overhead_kbps = controller_.PricedOverheadKbps();
  snapshot.estimate_counters = controller_.estimate_counters();
  snapshot.quality_changes = controller_.quality().changes();
  snapshot.fps_changes = controller_.quality().fps_changes();
  const std::optional<ReceiveHealthInput> policy_health =
      controller_.ReceiveHealth(now);
  snapshot.policy_receive_health = policy_health.has_value()
                                       ? policy_health->health_share
                                       : -1.0;
  snapshot.policy_receive_health_run =
      policy_health.has_value() ? policy_health->incomplete_run : 0;
  snapshot.policy_receive_delay_spread_ms =
      policy_health.has_value() ? policy_health->delay_spread_ms : 0;
  snapshot.policy_receive_plis =
      policy_health.has_value() ? policy_health->pli_window : 0;
  snapshot.policy_receive_window_frames =
      policy_health.has_value() ? policy_health->window_frames : 0;
  snapshot.policy_receive_incomplete =
      policy_health.has_value() ? policy_health->incomplete_window : 0;
  snapshot.policy_receive_decode_ratio =
      policy_health.has_value() ? policy_health->decode_ratio : -1.0;
  snapshot.policy_health_hold = controller_.quality().health_hold();
  snapshot.erasure_loss = controller_.ErasureLoss();

  MutexLock lock(&stats_mutex_);
  snapshot.input = input_stats_;
  snapshot.connect_start = connect_start_;
  snapshot.first_path_ready = controller_.FirstPathReadyAt();
  snapshot.media_ready = controller_.MediaReady();
  snapshot.direct_failed = controller_.direct_failed();
  snapshot.active_count = controller_.active_count();
  snapshot.rtcp_received = rtcp_received_;
  snapshot.rtcp_duplicates = rtcp_duplicates_;
  snapshot.nack_received = nack_received_;
  snapshot.pli_received = pli_received_;
  snapshot.keyframe_requests_sent = keyframe_requests_sent_;
  stats_ = std::move(snapshot);
}

SessionStats MultipathSession::GetStats() const {
  MutexLock lock(&stats_mutex_);
  return stats_;
}

}  // namespace multipath
}  // namespace webrtc
