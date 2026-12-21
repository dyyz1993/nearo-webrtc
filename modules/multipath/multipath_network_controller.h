/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_MULTIPATH_NETWORK_CONTROLLER_H_
#define MODULES_MULTIPATH_MULTIPATH_NETWORK_CONTROLLER_H_

#include <memory>

#include "api/transport/network_control.h"
#include "api/units/time_delta.h"

namespace webrtc {
namespace multipath {

// Where the Call level bitrate comes from in a multipath session.
class MultipathRateSource {
 public:
  virtual ~MultipathRateSource() = default;
  // Video bitrate the encoder should be told, 0 when nothing can be sent.
  virtual int EncoderTargetKbps() const = 0;
  // Bandwidth the path set can carry on the wire.
  virtual int AggregateRateKbps() const = 0;
  // Packet loss over the active paths, weighted by their rate.
  virtual double LossRatio() const = 0;
  // Lowest round trip time of the active paths.
  virtual TimeDelta RoundTripTime() const = 0;
};

// `NetworkControllerInterface` for `Call` that replaces the single path
// bandwidth estimator. The stock estimator sees one transport; with
// `PathController` measuring every path on its own and watching for shared
// bottlenecks, the call wide target is the path set's aggregate minus parity
// and control traffic.
class MultipathNetworkController : public NetworkControllerInterface {
 public:
  MultipathNetworkController(const MultipathRateSource* rates,
                             TargetRateConstraints constraints);
  ~MultipathNetworkController() override;

  ABSL_MUST_USE_RESULT NetworkControlUpdate OnNetworkAvailability(
      NetworkAvailability) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnNetworkRouteChange(
      NetworkRouteChange) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnProcessInterval(
      ProcessInterval) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnRemoteBitrateReport(
      RemoteBitrateReport) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnRoundTripTimeUpdate(
      RoundTripTimeUpdate) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnSentPacket(SentPacket) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnReceivedPacket(
      ReceivedPacket) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnStreamsConfig(
      StreamsConfig) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnTargetRateConstraints(
      TargetRateConstraints) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnTransportLossReport(
      TransportLossReport) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnTransportPacketsFeedback(
      TransportPacketsFeedback) override;
  ABSL_MUST_USE_RESULT NetworkControlUpdate OnNetworkStateEstimate(
      NetworkStateEstimate) override;

 private:
  NetworkControlUpdate CurrentUpdate(Timestamp at_time);

  const MultipathRateSource* const rates_;
  TargetRateConstraints constraints_;
};

class MultipathNetworkControllerFactory
    : public NetworkControllerFactoryInterface {
 public:
  MultipathNetworkControllerFactory() = default;
  ~MultipathNetworkControllerFactory() override;

  // The session sets itself as the source once it is constructed.
  void set_rate_source(const MultipathRateSource* rates) { rates_ = rates; }

  std::unique_ptr<NetworkControllerInterface> Create(
      NetworkControllerConfig config) override;
  TimeDelta GetProcessInterval() const override;

 private:
  const MultipathRateSource* rates_ = nullptr;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_MULTIPATH_NETWORK_CONTROLLER_H_
