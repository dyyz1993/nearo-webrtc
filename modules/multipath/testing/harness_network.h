/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef MODULES_MULTIPATH_TESTING_HARNESS_NETWORK_H_
#define MODULES_MULTIPATH_TESTING_HARNESS_NETWORK_H_

#include <functional>
#include <string>
#include <vector>

#include "modules/multipath/path_session.h"
#include "modules/multipath/testing/simulated_path_types.h"

namespace webrtc {
namespace multipath {
namespace testing {

// The network the harness runs a session over. Two implementations:
// `SimulatedPathNetwork`, the packet level simulation with per path shaping,
// and the UDP backed network of `--wire=udp`, where the paths are real
// sockets and the shaping comes from the kernel (netem on loopback).
//
// The shaping hooks (`SetCapacity`, `SetLoss`, ...) only exist for the
// simulation; the UDP implementation leaves them out of the wire by
// rejecting the flags and scenarios that would call them.
class HarnessNetwork {
 public:
  virtual ~HarnessNetwork() = default;

  // Adds one candidate path, in the order the candidate list was built.
  virtual void AddPath(const SimulatedPathConfig& path) = 0;
  // Paths in `path_ids` share one more queue of `capacity_kbps`.
  virtual void AddSharedBottleneck(const std::string& name,
                                   int capacity_kbps,
                                   const std::vector<std::string>& path_ids) = 0;
  virtual void SetEndpoints(MultipathSession* controlled,
                            MultipathSession* controller) = 0;
  // `PathLink` for each endpoint's session.
  virtual PathLink* controlled_link() = 0;
  virtual PathLink* controller_link() = 0;
  // Called for every packet the simulation sent, delivered or lost. The UDP
  // network takes it and stays silent.
  virtual void set_tap(std::function<void(const WireEvent&)> tap) = 0;
  virtual std::vector<SimulatedPathMetrics> GetMetrics() const = 0;

  // Scenario hooks of the simulated wire. They shape the links of the
  // simulation; the flags and scenarios that reach them are rejected before
  // a `--wire=udp` run starts, and the udp implementation only logs.
  virtual void EditAllPaths(
      const std::function<void(SimulatedLinkConfig&)>& edit) = 0;
  virtual void SetUp(const std::string& path_id, bool up) = 0;
  virtual void SetCapacity(const std::string& path_id, int kbps) = 0;
  virtual void SetLoss(const std::string& path_id, double loss_ratio) = 0;
  virtual void SetSharedBottleneckCapacity(const std::string& name,
                                           int kbps) = 0;

  // Starts the wire. The simulation is always live; the UDP network spawns
  // its receive threads here. Call on the session queue, after the paths
  // and endpoints are set.
  virtual void Start() {}
  // Stops the wire (joins its threads, closes its sockets). The simulation
  // has nothing to stop; the UDP network must be stopped on the session
  // queue after the sessions have stopped.
  virtual void Stop() {}
};

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_TESTING_HARNESS_NETWORK_H_
