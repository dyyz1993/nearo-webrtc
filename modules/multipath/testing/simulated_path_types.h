/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef MODULES_MULTIPATH_TESTING_SIMULATED_PATH_TYPES_H_
#define MODULES_MULTIPATH_TESTING_SIMULATED_PATH_TYPES_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "api/units/timestamp.h"
#include "modules/multipath/multipath_protocol.h"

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

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_TESTING_SIMULATED_PATH_TYPES_H_
