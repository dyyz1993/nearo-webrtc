/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/testing/simulated_path_network.h"

#include <algorithm>
#include <utility>

#include "rtc_base/checks.h"

namespace webrtc {
namespace multipath {
namespace testing {

SimulatedPathNetwork::SimulatedPathNetwork(Config config)
    : config_(config), rng_(config.seed) {
  RTC_DCHECK(config_.queue);
  RTC_DCHECK(config_.clock);
}

SimulatedPathNetwork::~SimulatedPathNetwork() = default;

void SimulatedPathNetwork::AddPath(const SimulatedPathConfig& path) {
  RTC_DCHECK(config_.queue->IsCurrent());
  RTC_DCHECK(FindLink(path.id) == nullptr);
  auto link = std::make_unique<Link>();
  link->config = path;
  link->a_to_b.capacity_kbps = path.a_to_b.capacity_kbps;
  link->a_to_b.queue_limit_ms = path.a_to_b.queue_limit_ms;
  link->b_to_a.capacity_kbps = path.b_to_a.capacity_kbps;
  link->b_to_a.queue_limit_ms = path.b_to_a.queue_limit_ms;
  SimulatedPathMetrics metrics;
  metrics.id = path.id;
  metrics_.push_back(metrics);
  links_[path.id] = std::move(link);
}

void SimulatedPathNetwork::AddSharedBottleneck(
    const std::string& name,
    int capacity_kbps,
    const std::vector<std::string>& path_ids) {
  RTC_DCHECK(config_.queue->IsCurrent());
  auto shared = std::make_unique<SharedBottleneck>();
  shared->name = name;
  shared->queue.capacity_kbps = capacity_kbps;
  shared->queue.queue_limit_ms = 150;
  for (const std::string& path_id : path_ids) {
    Link* link = FindLink(path_id);
    RTC_DCHECK(link != nullptr);
    if (link != nullptr) {
      link->shared_bottleneck = name;
    }
  }
  shared_[name] = std::move(shared);
}

void SimulatedPathNetwork::SetEndpoints(MultipathSession* controlled,
                                        MultipathSession* controller) {
  RTC_DCHECK(config_.queue->IsCurrent());
  controlled_ = controlled;
  controller_ = controller;
}

SimulatedPathMetrics& SimulatedPathNetwork::Metrics(
    const std::string& path_id) {
  for (SimulatedPathMetrics& metrics : metrics_) {
    if (metrics.id == path_id) {
      return metrics;
    }
  }
  RTC_DCHECK_NOTREACHED();
  return metrics_.front();
}

int64_t SimulatedPathNetwork::TransmissionTimeUs(size_t bytes,
                                                 int capacity_kbps) {
  return static_cast<int64_t>(bytes) * 8 * 1000 / std::max(1, capacity_kbps);
}

auto SimulatedPathNetwork::FindLink(const std::string& path_id) -> Link* {
  const auto it = links_.find(path_id);
  return it == links_.end() ? nullptr : it->second.get();
}

auto SimulatedPathNetwork::QueueOf(Link& link, WireDirection direction)
    -> Queue* {
  return direction == WireDirection::kAToB ? &link.a_to_b : &link.b_to_a;
}

auto SimulatedPathNetwork::ConfigOf(Link& link, WireDirection direction)
    -> SimulatedLinkConfig* {
  return direction == WireDirection::kAToB ? &link.config.a_to_b
                                           : &link.config.b_to_a;
}

int64_t SimulatedPathNetwork::Enqueue(Queue* queue,
                                      int64_t now_us,
                                      Packet packet) {
  const int64_t transmission_us =
      TransmissionTimeUs(packet.bytes, queue->capacity_kbps);
  const int64_t previous_us =
      queue->last_depart.IsFinite() && queue->last_depart.us() > now_us
          ? queue->last_depart.us()
          : now_us;
  const int64_t depart_us = previous_us + transmission_us;
  packet.depart_time = Timestamp::Micros(depart_us);
  // Tail drop: a packet that would wait longer than the queue limit is
  // the one that overflows the buffer.
  if (depart_us - transmission_us - now_us >
      static_cast<int64_t>(queue->queue_limit_ms) * 1000) {
    return -1;
  }
  queue->last_depart = packet.depart_time;
  queue->packets.push_back(std::move(packet));
  return depart_us;
}

void SimulatedPathNetwork::ScheduleDrain(Queue* queue,
                                         int64_t at_us,
                                         std::function<void()> drain) {
  const int64_t now_us = NowUs(config_);
  const TimeDelta delay =
      TimeDelta::Micros(std::max<int64_t>(0, at_us - now_us));
  queue->drain_at = Timestamp::Micros(at_us);
  queue->drain_posted = true;
  // Every new drain makes the older ones stale, so a queue never ends up
  // with several live drains reposting themselves.
  const uint64_t generation = ++queue->drain_generation;
  config_.queue->PostDelayedTask(
      SafeTask(safety_.flag(), [queue, drain = std::move(drain),
                                generation] {
        if (generation != queue->drain_generation) {
          return;
        }
        queue->drain_posted = false;
        drain();
      }),
      delay);
}

void SimulatedPathNetwork::RecomputeDepartures(Queue* queue,
                                                int64_t now_us) {
  if (queue->packets.empty()) {
    queue->last_depart = Timestamp::MinusInfinity();
    return;
  }
  int64_t previous_us = now_us;
  for (Packet& packet : queue->packets) {
    const int64_t depart_us =
        previous_us + TransmissionTimeUs(packet.bytes, queue->capacity_kbps);
    packet.depart_time = Timestamp::Micros(depart_us);
    previous_us = depart_us;
  }
  queue->last_depart = Timestamp::Micros(previous_us);
}

void SimulatedPathNetwork::Deliver(Packet packet, WireDirection direction) {
  Link* link = FindLink(packet.path);
  if (link == nullptr) {
    return;
  }
  SimulatedLinkConfig* config = ConfigOf(*link, direction);
  const Timestamp now = config_.clock->CurrentTime();
  const int64_t jitter_us =
      config->jitter_ms > 0
          ? std::uniform_int_distribution<int64_t>(
                0, static_cast<int64_t>(config->jitter_ms) * 1000)(rng_)
          : 0;
  const Timestamp arrival = now + TimeDelta::Millis(config->base_delay_ms) +
                            TimeDelta::Micros(jitter_us);
  const int64_t queue_delay_ms = packet.queue_delay_ms;
  const std::string path = packet.path;
  const size_t bytes = packet.bytes;
  const PathFrameType type = packet.type;
  config_.queue->PostDelayedTask(
      SafeTask(safety_.flag(),
               [this, packet = std::move(packet), direction, queue_delay_ms,
                path, bytes, type]() mutable {
                 Tap({config_.clock->CurrentTime(), path, direction,
                      WireEventKind::kDelivered, type, -1, bytes,
                      queue_delay_ms});
                 SimulatedPathMetrics& metrics = Metrics(path);
                 if (direction == WireDirection::kAToB) {
                   ++metrics.a_to_b_delivered;
                 } else {
                   ++metrics.b_to_a_delivered;
                 }
                 MultipathSession* endpoint =
                     direction == WireDirection::kAToB ? controller_
                                                       : controlled_;
                 if (endpoint != nullptr) {
                   endpoint->OnDatagram(
                       packet.path,
                       std::span<const uint8_t>(packet.data.data(),
                                                packet.data.size()));
                 }
               }),
      arrival - now);
}

void SimulatedPathNetwork::DrainShared(const std::string& name) {
  const auto it = shared_.find(name);
  if (it == shared_.end()) {
    return;
  }
  Queue* queue = &it->second->queue;
  const int64_t now_us = NowUs(config_);
  while (!queue->packets.empty() &&
         queue->packets.front().depart_time.us() <= now_us) {
    Packet packet = std::move(queue->packets.front());
    queue->packets.pop_front();
    // What the shared queue added to the transit time: from when the
    // packet entered it until its scheduled departure, as with the link
    // queues. Draining later than that is scheduler lag, not queueing.
    packet.queue_delay_ms +=
        (packet.depart_time - packet.enqueue_time).ms();
    Deliver(std::move(packet), WireDirection::kAToB);
  }
  if (queue->packets.empty()) {
    queue->last_depart = Timestamp::MinusInfinity();
  } else {
    ScheduleDrain(queue, queue->packets.front().depart_time.us(),
                  [this, name] { DrainShared(name); });
  }
}

void SimulatedPathNetwork::DrainLink(const std::string& path_id,
                                     WireDirection direction) {
  Link* link = FindLink(path_id);
  if (link == nullptr) {
    return;
  }
  Queue* queue = QueueOf(*link, direction);
  SimulatedLinkConfig* config = ConfigOf(*link, direction);
  const Timestamp now = config_.clock->CurrentTime();
  int& burst_left =
      direction == WireDirection::kAToB ? link->burst_left_a_to_b
                                        : link->burst_left_b_to_a;
  while (!queue->packets.empty() && queue->packets.front().depart_time <= now) {
    Packet packet = std::move(queue->packets.front());
    queue->packets.pop_front();
    const int64_t link_delay_ms =
        (packet.depart_time - packet.enqueue_time).ms();
    packet.queue_delay_ms += link_delay_ms;

    const bool lost =
        burst_left > 0 ||
        (config->loss_ratio > 0 &&
         std::uniform_real_distribution<double>(0.0, 1.0)(rng_) <
             config->loss_ratio);
    if (lost) {
      burst_left = burst_left > 0 ? burst_left - 1
                                  : config->loss_burst_packets;
      Tap({now, path_id, direction, WireEventKind::kLost, packet.type, -1,
           packet.bytes, link_delay_ms});
      SimulatedPathMetrics& metrics = Metrics(path_id);
      if (direction == WireDirection::kAToB) {
        ++metrics.a_to_b_lost;
      } else {
        ++metrics.b_to_a_lost;
      }
      continue;
    }

    if (direction == WireDirection::kAToB &&
        !link->shared_bottleneck.empty()) {
      // On to the queue the paths of this group share.
      SimulatedPathMetrics& metrics = Metrics(path_id);
      metrics.max_queue_delay_ms =
          std::max(metrics.max_queue_delay_ms, packet.queue_delay_ms);
      metrics.queue_delay_sum_ms += packet.queue_delay_ms;
      ++metrics.queue_delay_samples;
      packet.enqueue_time = now;
      // `Enqueue` takes the packet, so keep what the drop event reports
      // before handing it over.
      const PathFrameType packet_type = packet.type;
      const size_t packet_bytes = packet.bytes;
      const int64_t packet_delay_ms = packet.queue_delay_ms;
      const auto shared = shared_.find(link->shared_bottleneck);
      if (shared == shared_.end()) {
        continue;
      }
      const int64_t depart_us =
          Enqueue(&shared->second->queue, now.us(), std::move(packet));
      if (depart_us < 0) {
        Tap({now, path_id, direction, WireEventKind::kQueueDropped,
             packet_type, -1, packet_bytes, packet_delay_ms});
        ++metrics.a_to_b_queue_dropped;
        continue;
      }
      Queue* shared_queue = &shared->second->queue;
      const std::string name = link->shared_bottleneck;
      if (!shared_queue->drain_posted ||
          depart_us < shared_queue->drain_at.us()) {
        ScheduleDrain(shared_queue, depart_us,
                      [this, name] { DrainShared(name); });
      }
      continue;
    }

    if (direction == WireDirection::kAToB) {
      SimulatedPathMetrics& metrics = Metrics(path_id);
      metrics.max_queue_delay_ms =
          std::max(metrics.max_queue_delay_ms, packet.queue_delay_ms);
      metrics.queue_delay_sum_ms += packet.queue_delay_ms;
      ++metrics.queue_delay_samples;
    }
    Deliver(std::move(packet), direction);
  }
  if (queue->packets.empty()) {
    queue->last_depart = Timestamp::MinusInfinity();
  } else {
    ScheduleDrain(queue, queue->packets.front().depart_time.us(),
                  [this, path_id, direction] {
                    DrainLink(path_id, direction);
                  });
  }
}

bool SimulatedPathNetwork::Send(const std::string& path_id,
                                WireDirection direction,
                                std::span<const uint8_t> datagram) {
  RTC_DCHECK(config_.queue->IsCurrent());
  Link* link = FindLink(path_id);
  if (link == nullptr) {
    return false;
  }
  PathFrameHeader header;
  std::span<const uint8_t> payload;
  const PathFrameType type =
      ParsePathFrameHeader(datagram, &header, &payload)
          ? header.type
          : PathFrameType::kRtp;
  const Timestamp now = config_.clock->CurrentTime();
  const int rtp_payload_type =
      type == PathFrameType::kRtp && datagram.size() > kPathFrameHeaderSize + 1
          ? datagram[kPathFrameHeaderSize + 1] & 0x7F
          : -1;
  Tap({now, path_id, direction, WireEventKind::kSent, type,
       rtp_payload_type, datagram.size(), 0});
  SimulatedPathMetrics& metrics = Metrics(path_id);
  if (direction == WireDirection::kAToB) {
    ++metrics.a_to_b_sent;
    metrics.a_to_b_bytes += datagram.size();
  } else {
    ++metrics.b_to_a_sent;
  }

  SimulatedLinkConfig* config = ConfigOf(*link, direction);
  if (!config->up) {
    // A dead path takes the packet and swallows it, which is what a broken
    // route does: the sender learns it from the silence that follows.
    Tap({now, path_id, direction, WireEventKind::kLost, type,
         rtp_payload_type, datagram.size(), 0});
    if (direction == WireDirection::kAToB) {
      ++metrics.a_to_b_lost;
    } else {
      ++metrics.b_to_a_lost;
    }
    return true;
  }

  Packet packet;
  packet.enqueue_time = now;
  packet.bytes = datagram.size();
  packet.data = Buffer(datagram.data(), datagram.size());
  packet.path = path_id;
  packet.type = type;
  Queue* queue = QueueOf(*link, direction);
  const int64_t depart_us = Enqueue(queue, now.us(), std::move(packet));
  if (depart_us < 0) {
    Tap({now, path_id, direction, WireEventKind::kQueueDropped, type,
         rtp_payload_type, datagram.size(), 0});
    if (direction == WireDirection::kAToB) {
      ++metrics.a_to_b_queue_dropped;
    }
    return true;
  }
  if (!queue->drain_posted || depart_us < queue->drain_at.us()) {
    ScheduleDrain(queue, depart_us, [this, path_id, direction] {
      DrainLink(path_id, direction);
    });
  }
  return true;
}

void SimulatedPathNetwork::SetCapacity(const std::string& path_id, int kbps) {
  RTC_DCHECK(config_.queue->IsCurrent());
  Link* link = FindLink(path_id);
  if (link == nullptr) {
    return;
  }
  const int64_t now_us = NowUs(config_);
  for (const WireDirection direction :
       {WireDirection::kAToB, WireDirection::kBToA}) {
    ConfigOf(*link, direction)->capacity_kbps = kbps;
    Queue* queue = QueueOf(*link, direction);
    queue->capacity_kbps = kbps;
    // Packets already waiting are served at the new rate.
    RecomputeDepartures(queue, now_us);
    if (!queue->packets.empty()) {
      ScheduleDrain(queue, queue->packets.front().depart_time.us(),
                    [this, path_id, direction] {
                      DrainLink(path_id, direction);
                    });
    }
  }
}

void SimulatedPathNetwork::SetLoss(const std::string& path_id,
                                   double loss_ratio) {
  SetBurstLoss(path_id, loss_ratio, 0);
}

void SimulatedPathNetwork::SetBurstLoss(const std::string& path_id,
                                        double loss_ratio,
                                        int burst_packets) {
  RTC_DCHECK(config_.queue->IsCurrent());
  Link* link = FindLink(path_id);
  if (link == nullptr) {
    return;
  }
  for (const WireDirection direction :
       {WireDirection::kAToB, WireDirection::kBToA}) {
    SimulatedLinkConfig* config = ConfigOf(*link, direction);
    config->loss_ratio = loss_ratio;
    config->loss_burst_packets = burst_packets;
  }
  // A burst that an earlier configuration started does not continue under
  // the new one.
  link->burst_left_a_to_b = 0;
  link->burst_left_b_to_a = 0;
}

void SimulatedPathNetwork::SetDelay(const std::string& path_id,
                                    int base_delay_ms) {
  RTC_DCHECK(config_.queue->IsCurrent());
  Link* link = FindLink(path_id);
  if (link == nullptr) {
    return;
  }
  link->config.a_to_b.base_delay_ms = base_delay_ms / 2;
  link->config.b_to_a.base_delay_ms = base_delay_ms - base_delay_ms / 2;
}

void SimulatedPathNetwork::SetJitter(const std::string& path_id,
                                     int jitter_ms) {
  RTC_DCHECK(config_.queue->IsCurrent());
  Link* link = FindLink(path_id);
  if (link == nullptr) {
    return;
  }
  link->config.a_to_b.jitter_ms = jitter_ms;
  link->config.b_to_a.jitter_ms = jitter_ms;
}

void SimulatedPathNetwork::SetUp(const std::string& path_id, bool up) {
  RTC_DCHECK(config_.queue->IsCurrent());
  Link* link = FindLink(path_id);
  if (link == nullptr) {
    return;
  }
  link->config.a_to_b.up = up;
  link->config.b_to_a.up = up;
}

void SimulatedPathNetwork::SetSharedBottleneckCapacity(const std::string& name,
                                                        int kbps) {
  RTC_DCHECK(config_.queue->IsCurrent());
  const auto it = shared_.find(name);
  if (it == shared_.end()) {
    return;
  }
  Queue* queue = &it->second->queue;
  queue->capacity_kbps = kbps;
  RecomputeDepartures(queue, NowUs(config_));
  if (!queue->packets.empty()) {
    ScheduleDrain(queue, queue->packets.front().depart_time.us(),
                  [this, name] { DrainShared(name); });
  }
}

void SimulatedPathNetwork::EditAllPaths(
    const std::function<void(SimulatedLinkConfig&)>& edit) {
  RTC_DCHECK(config_.queue->IsCurrent());
  const int64_t now_us = NowUs(config_);
  for (auto& [path_id, link] : links_) {
    for (const WireDirection direction :
         {WireDirection::kAToB, WireDirection::kBToA}) {
      SimulatedLinkConfig* config = ConfigOf(*link, direction);
      edit(*config);
      Queue* queue = QueueOf(*link, direction);
      queue->capacity_kbps = config->capacity_kbps;
      queue->queue_limit_ms = config->queue_limit_ms;
      RecomputeDepartures(queue, now_us);
      if (!queue->packets.empty()) {
        ScheduleDrain(queue, queue->packets.front().depart_time.us(),
                      [this, path_id, direction] {
                        DrainLink(path_id, direction);
                      });
      }
    }
  }
}

std::vector<SimulatedLinkConfig> SimulatedPathNetwork::GetLinkConfig(
    const std::string& path_id) const {
  const auto it = links_.find(path_id);
  if (it == links_.end()) {
    return {};
  }
  return {it->second->config.a_to_b, it->second->config.b_to_a};
}

std::vector<SimulatedPathMetrics> SimulatedPathNetwork::GetMetrics() const {
  RTC_DCHECK(config_.queue->IsCurrent());
  return metrics_;
}

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc
