/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "modules/multipath/testing/udp_path_network.h"

#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {
namespace multipath {
namespace testing {

namespace {
constexpr const char* kLoopback = "127.0.0.1";
}  // namespace

UdpHarnessNetwork::UdpHarnessNetwork(Config config)
    : config_(config),
      controlled_(nearo::UdpPathNetwork::Config{config_.queue, kLoopback,
                                                config_.remote_ip}),
      controller_(nearo::UdpPathNetwork::Config{config_.queue, kLoopback,
                                                config_.remote_ip}) {}

UdpHarnessNetwork::~UdpHarnessNetwork() {
  Stop();
}

void UdpHarnessNetwork::AddPath(const SimulatedPathConfig& path) {
  RTC_DCHECK(!started_);
  // Path `i` of the candidate list: the controlled side owns port
  // `base + 2i`, the controller side `base + 2i + 1`.
  const uint16_t controlled_port =
      config_.port_base + static_cast<uint16_t>(2 * path_count_);
  const uint16_t controller_port = controlled_port + 1;
  ++path_count_;
  if (path.is_direct && config_.drop_direct) {
    // The sockets exist so the port map of the run script stays the same,
    // but the sessions see a path that never answers.
    controlled_.DropPath(path.id);
    controller_.DropPath(path.id);
  }
  if (!controlled_.AddPath(path.id, config_.remote_ip, controller_port,
                           controlled_port)) {
    RTC_LOG(LS_ERROR) << "udp wire: no socket for controlled side of "
                      << path.id;
  }
  if (!controller_.AddPath(path.id, config_.remote_ip, controlled_port,
                           controller_port)) {
    RTC_LOG(LS_ERROR) << "udp wire: no socket for controller side of "
                      << path.id;
  }
}

void UdpHarnessNetwork::AddSharedBottleneck(
    const std::string& name,
    int capacity_kbps,
    const std::vector<std::string>& path_ids) {
  RTC_LOG(LS_ERROR) << "udp wire: no shared bottleneck on real sockets ("
                    << name << ", " << capacity_kbps << " kbps)";
}

void UdpHarnessNetwork::SetEndpoints(MultipathSession* controlled,
                                     MultipathSession* controller) {
  RTC_DCHECK(!started_);
  controlled_.SetSession(controlled);
  controller_.SetSession(controller);
}

PathLink* UdpHarnessNetwork::controlled_link() {
  return controlled_.link();
}

PathLink* UdpHarnessNetwork::controller_link() {
  return controller_.link();
}

std::vector<SimulatedPathMetrics> UdpHarnessNetwork::GetMetrics() const {
  // The real wire has no per packet ledger; what the session saw is in the
  // session stats and its reports.
  return {};
}

// Unreachable: the flags and scenarios that reach these hooks are rejected
// at flag parsing on the udp wire.
void UdpHarnessNetwork::EditAllPaths(
    const std::function<void(SimulatedLinkConfig&)>&) {
  RTC_LOG(LS_ERROR) << "udp wire: cannot edit links of real sockets";
}
void UdpHarnessNetwork::SetUp(const std::string& path_id, bool up) {
  RTC_LOG(LS_ERROR) << "udp wire: cannot set up=" << up << " of " << path_id;
}
void UdpHarnessNetwork::SetCapacity(const std::string& path_id, int kbps) {
  RTC_LOG(LS_ERROR) << "udp wire: cannot shape " << path_id << " to "
                    << kbps << " kbps";
}
void UdpHarnessNetwork::SetLoss(const std::string& path_id, double loss) {
  RTC_LOG(LS_ERROR) << "udp wire: cannot set loss " << loss << " of "
                    << path_id;
}
void UdpHarnessNetwork::SetSharedBottleneckCapacity(const std::string& name,
                                                    int kbps) {
  RTC_LOG(LS_ERROR) << "udp wire: no shared bottleneck on real sockets ("
                    << name << ", " << kbps << " kbps)";
}

void UdpHarnessNetwork::Start() {
  RTC_DCHECK(!started_);
  RTC_DCHECK(path_count_ > 0);
  started_ = true;
  controlled_.Start();
  controller_.Start();
}

void UdpHarnessNetwork::Stop() {
  if (!started_) {
    return;
  }
  started_ = false;
  controlled_.Stop();
  controller_.Stop();
}

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc
