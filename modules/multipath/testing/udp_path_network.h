/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef MODULES_MULTIPATH_TESTING_UDP_PATH_NETWORK_H_
#define MODULES_MULTIPATH_TESTING_UDP_PATH_NETWORK_H_

#include <memory>
#include <string>
#include <vector>

#include "modules/multipath/testing/harness_network.h"
#include "nearo/transport/udp_path_link.h"

namespace webrtc {
namespace multipath {
namespace testing {

// The `--wire=udp` backend of the harness: the candidate paths of the two
// endpoints are real UDP sockets on the loopback interface, and the loss
// and delay the session sees come from the kernel (netem), not from this
// class. There is nothing to shape here - the flags that would shape the
// simulation are rejected before a run starts.
//
// Port layout of path `i`, in `AddPath` order: the controlled side binds
// `port_base + 2i`, the controller side binds `port_base + 2i + 1`, and
// every socket is connected to the port of its peer. The netem setup of the
// run script keys on the same ports.
class UdpHarnessNetwork : public HarnessNetwork {
 public:
  struct Config {
    TaskQueueBase* queue = nullptr;
    // First UDP port of the controlled side. The run reserves
    // `2 * path_count` consecutive ports from here.
    uint16_t port_base = 43008;
    // Address the path sockets send to. The peer's own address by default;
    // the address of a link shaper when one sits between the endpoints.
    std::string remote_ip = "127.0.0.1";
    // true: the direct path is a blackhole (its sends are dropped), the
    // shape of the `direct_blackhole` scenario on real sockets.
    bool drop_direct = false;
  };

  explicit UdpHarnessNetwork(Config config);
  ~UdpHarnessNetwork() override;

  void AddPath(const SimulatedPathConfig& path) override;
  void AddSharedBottleneck(const std::string& name,
                           int capacity_kbps,
                           const std::vector<std::string>& path_ids) override;
  void SetEndpoints(MultipathSession* controlled,
                    MultipathSession* controller) override;
  PathLink* controlled_link() override;
  PathLink* controller_link() override;
  void set_tap(std::function<void(const WireEvent&)> tap) override {}
  std::vector<SimulatedPathMetrics> GetMetrics() const override;
  // The flags that reach these are rejected on the udp wire; the methods
  // exist so a mistake still says so instead of silently doing nothing.
  void EditAllPaths(
      const std::function<void(SimulatedLinkConfig&)>& edit) override;
  void SetUp(const std::string& path_id, bool up) override;
  void SetCapacity(const std::string& path_id, int kbps) override;
  void SetLoss(const std::string& path_id, double loss_ratio) override;
  void SetSharedBottleneckCapacity(const std::string& name,
                                   int kbps) override;
  void Start() override;
  void Stop() override;

 private:
  const Config config_;
  nearo::UdpPathNetwork controlled_;
  nearo::UdpPathNetwork controller_;
  int path_count_ = 0;
  bool started_ = false;
};

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_TESTING_UDP_PATH_NETWORK_H_
