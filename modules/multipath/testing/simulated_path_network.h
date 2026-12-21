/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_TESTING_SIMULATED_PATH_NETWORK_H_
#define MODULES_MULTIPATH_TESTING_SIMULATED_PATH_NETWORK_H_

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "api/task_queue/pending_task_safety_flag.h"
#include "api/task_queue/task_queue_base.h"
#include "api/units/timestamp.h"
#include "modules/multipath/multipath_protocol.h"
#include "modules/multipath/path_session.h"
#include "rtc_base/buffer.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {
namespace multipath {
namespace testing {

// One direction of a simulated path.
struct SimulatedLinkConfig {
  // Bottleneck rate of the link.
  int capacity_kbps = 5000;
  // Propagation delay.
  int base_delay_ms = 25;
  // Extra delay drawn uniformly from [0, jitter_ms].
  int jitter_ms = 2;
  // Independent per packet loss.
  double loss_ratio = 0.0;
  // A lost packet is followed by this many more lost packets (burst loss).
  int loss_burst_packets = 0;
  // Queuing delay a packet may reach before it is dropped (tail drop).
  int queue_limit_ms = 300;
  // false turns the link into a blackhole: packets are taken and dropped.
  bool up = true;
};

struct SimulatedPathConfig {
  std::string id;
  bool is_direct = false;
  SimulatedLinkConfig a_to_b;  // Controlled side to controller side.
  SimulatedLinkConfig b_to_a;  // Control input and feedback.
};

enum class WireDirection { kAToB, kBToA };
enum class WireEventKind { kSent, kDelivered, kLost, kQueueDropped };

struct WireEvent {
  Timestamp time;
  std::string path;
  WireDirection direction;
  WireEventKind kind;
  PathFrameType type = PathFrameType::kProbe;
  // RTP payload type for kRtp events, -1 otherwise.
  int rtp_payload_type = -1;
  size_t bytes = 0;
  // Queuing delay the packet saw in the link (and shared) queues.
  int64_t queue_delay_ms = 0;
};

struct SimulatedPathMetrics {
  std::string id;
  // Controlled side to controller side.
  uint64_t a_to_b_sent = 0;
  uint64_t a_to_b_delivered = 0;
  uint64_t a_to_b_lost = 0;
  uint64_t a_to_b_queue_dropped = 0;
  uint64_t a_to_b_bytes = 0;
  // Controller side to controlled side.
  uint64_t b_to_a_sent = 0;
  uint64_t b_to_a_delivered = 0;
  uint64_t b_to_a_lost = 0;
  int64_t max_queue_delay_ms = 0;
  int64_t queue_delay_sum_ms = 0;
  uint64_t queue_delay_samples = 0;
};

// Packet level simulation of the candidate paths between the two endpoints
// of a multipath session.
//
// Each direction of a path is a FIFO link with a rate limit (a queue builds
// up when more is offered than the link carries), a propagation delay,
// jitter, independent random loss with optional bursts, and tail drop when
// the queuing delay exceeds a limit. A shared bottleneck is a second rate
// limited queue that several paths pass through, which is what a home
// uplink is to a set of relays.
//
// Everything runs on `queue`. The random draws come from one seeded
// generator, so a scenario is reproducible.
class SimulatedPathNetwork {
 public:
  struct Config {
    TaskQueueBase* queue = nullptr;
    Clock* clock = nullptr;
    uint32_t seed = 1;
  };

  explicit SimulatedPathNetwork(Config config);
  ~SimulatedPathNetwork();

  void AddPath(const SimulatedPathConfig& path);
  // Paths in `path_ids` share one more queue (controlled to controller
  // direction) of `capacity_kbps`.
  void AddSharedBottleneck(const std::string& name,
                           int capacity_kbps,
                           const std::vector<std::string>& path_ids);
  void SetEndpoints(MultipathSession* controlled,
                    MultipathSession* controller);

  // `PathLink` for each endpoint's session.
  PathLink* controlled_link() { return &controlled_link_; }
  PathLink* controller_link() { return &controller_link_; }

  // Called for every packet that is sent, delivered or dropped, on `queue`.
  void set_tap(std::function<void(const WireEvent&)> tap) {
    tap_ = std::move(tap);
  }

  // Scenario hooks, all on `queue`.
  void SetCapacity(const std::string& path_id, int kbps);
  void SetLoss(const std::string& path_id, double loss_ratio);
  void SetBurstLoss(const std::string& path_id,
                    double loss_ratio,
                    int burst_packets);
  void SetDelay(const std::string& path_id, int base_delay_ms);
  void SetJitter(const std::string& path_id, int jitter_ms);
  void SetUp(const std::string& path_id, bool up);
  void SetSharedBottleneckCapacity(const std::string& name, int kbps);
  // Applies `edit` to both directions of every path.
  void EditAllPaths(const std::function<void(SimulatedLinkConfig&)>& edit);

  // Both directions of one path, in the order (a_to_b, b_to_a).
  std::vector<SimulatedLinkConfig> GetLinkConfig(
      const std::string& path_id) const;
  std::vector<SimulatedPathMetrics> GetMetrics() const;

 private:
  struct Packet {
    Timestamp enqueue_time = Timestamp::MinusInfinity();
    Timestamp depart_time = Timestamp::MinusInfinity();
    int64_t queue_delay_ms = 0;
    size_t bytes = 0;
    Buffer data;
    std::string path;
    PathFrameType type = PathFrameType::kProbe;
  };

  // A rate limited FIFO queue.
  struct Queue {
    int capacity_kbps = 0;
    int queue_limit_ms = 300;
    std::deque<Packet> packets;
    // Departure time of the last queued packet.
    Timestamp last_depart = Timestamp::MinusInfinity();
    Timestamp drain_at = Timestamp::MinusInfinity();
    bool drain_posted = false;
    uint64_t drain_generation = 0;
  };

  struct Link {
    SimulatedPathConfig config;
    Queue a_to_b;
    Queue b_to_a;
    std::string shared_bottleneck;
    int burst_left_a_to_b = 0;
    int burst_left_b_to_a = 0;
  };

  struct SharedBottleneck {
    std::string name;
    Queue queue;
  };

  class EndpointLink : public PathLink {
   public:
    EndpointLink(SimulatedPathNetwork* network, WireDirection direction)
        : network_(network), direction_(direction) {}
    bool SendDatagram(const std::string& path_id,
                      std::span<const uint8_t> datagram) override {
      return network_->Send(path_id, direction_, datagram);
    }

   private:
    SimulatedPathNetwork* const network_;
    const WireDirection direction_;
  };

  bool Send(const std::string& path_id,
            WireDirection direction,
            std::span<const uint8_t> datagram);
  Link* FindLink(const std::string& path_id);
  static Queue* QueueOf(Link& link, WireDirection direction);
  static SimulatedLinkConfig* ConfigOf(Link& link, WireDirection direction);
  // Queues `packet` behind what is already waiting. Returns its departure
  // time, or -1 when the queuing delay would exceed the limit of the queue.
  static int64_t Enqueue(Queue* queue, int64_t now_us, Packet packet);
  void ScheduleDrain(Queue* queue,
                     int64_t at_us,
                     std::function<void()> drain);
  void DrainLink(const std::string& path_id, WireDirection direction);
  void DrainShared(const std::string& name);
  void Deliver(Packet packet, WireDirection direction);
  void RecomputeDepartures(Queue* queue, int64_t now_us);
  void Tap(const WireEvent& event) {
    if (tap_) {
      tap_(event);
    }
  }
  SimulatedPathMetrics& Metrics(const std::string& path_id);
  static int64_t NowUs(const Config& config) {
    return config.clock->CurrentTime().us();
  }
  // Microseconds a packet of `bytes` needs on a link of `capacity_kbps`.
  static int64_t TransmissionTimeUs(size_t bytes, int capacity_kbps);

  const Config config_;
  EndpointLink controlled_link_{this, WireDirection::kAToB};
  EndpointLink controller_link_{this, WireDirection::kBToA};
  MultipathSession* controlled_ = nullptr;
  MultipathSession* controller_ = nullptr;
  std::map<std::string, std::unique_ptr<Link>> links_;
  std::map<std::string, std::unique_ptr<SharedBottleneck>> shared_;
  std::function<void(const WireEvent&)> tap_;
  std::mt19937 rng_;
  std::vector<SimulatedPathMetrics> metrics_;
  // Drops the delivery and drain tasks that are still pending when the
  // network goes away.
  ScopedTaskSafety safety_;
};

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_TESTING_SIMULATED_PATH_NETWORK_H_
