/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/multipath_network_controller.h"

#include <algorithm>

#include "api/units/data_rate.h"
#include "rtc_base/checks.h"

namespace webrtc {
namespace multipath {
namespace {

// The multipath scheduler is the pacer of the bundle: it shapes every path
// on its own. The Call pacer only has to hand packets over without adding a
// queue of its own, so it runs well above any rate the paths can carry.
constexpr DataRate kCallPacerRate = DataRate::BitsPerSec(400'000'000);

}  // namespace

MultipathNetworkController::MultipathNetworkController(
    const MultipathRateSource* rates,
    TargetRateConstraints constraints)
    : rates_(rates), constraints_(constraints) {
  RTC_DCHECK(rates_);
}

MultipathNetworkController::~MultipathNetworkController() = default;

NetworkControlUpdate MultipathNetworkController::CurrentUpdate(
    Timestamp at_time) {
  NetworkControlUpdate update;
  TargetTransferRate target;
  target.at_time = at_time;
  DataRate rate = DataRate::KilobitsPerSec(rates_->EncoderTargetKbps());
  if (constraints_.min_data_rate.has_value()) {
    rate = std::max(rate, *constraints_.min_data_rate);
  }
  if (constraints_.max_data_rate.has_value()) {
    rate = std::min(rate, *constraints_.max_data_rate);
  }
  target.target_rate = rate;
  target.network_estimate.at_time = at_time;
  target.network_estimate.bandwidth =
      DataRate::KilobitsPerSec(rates_->AggregateRateKbps());
  target.network_estimate.loss_rate_ratio =
      static_cast<float>(rates_->LossRatio());
  target.network_estimate.round_trip_time = rates_->RoundTripTime();
  update.target_rate = target;
  update.pacer_config =
      PacerConfig::Create(at_time, kCallPacerRate, DataRate::Zero());
  return update;
}

NetworkControlUpdate MultipathNetworkController::OnNetworkAvailability(
    NetworkAvailability msg) {
  return CurrentUpdate(msg.at_time);
}

NetworkControlUpdate MultipathNetworkController::OnNetworkRouteChange(
    NetworkRouteChange) {
  return NetworkControlUpdate();
}

NetworkControlUpdate MultipathNetworkController::OnProcessInterval(
    ProcessInterval msg) {
  return CurrentUpdate(msg.at_time);
}

NetworkControlUpdate MultipathNetworkController::OnRemoteBitrateReport(
    RemoteBitrateReport) {
  return NetworkControlUpdate();
}

NetworkControlUpdate MultipathNetworkController::OnRoundTripTimeUpdate(
    RoundTripTimeUpdate) {
  return NetworkControlUpdate();
}

NetworkControlUpdate MultipathNetworkController::OnSentPacket(SentPacket) {
  return NetworkControlUpdate();
}

NetworkControlUpdate MultipathNetworkController::OnReceivedPacket(
    ReceivedPacket) {
  return NetworkControlUpdate();
}

NetworkControlUpdate MultipathNetworkController::OnStreamsConfig(
    StreamsConfig) {
  return NetworkControlUpdate();
}

NetworkControlUpdate MultipathNetworkController::OnTargetRateConstraints(
    TargetRateConstraints constraints) {
  constraints_ = constraints;
  return CurrentUpdate(constraints.at_time);
}

NetworkControlUpdate MultipathNetworkController::OnTransportLossReport(
    TransportLossReport) {
  return NetworkControlUpdate();
}

NetworkControlUpdate MultipathNetworkController::OnTransportPacketsFeedback(
    TransportPacketsFeedback) {
  // Per path feedback drives `PathController`; the call wide feedback is
  // not an estimate of anything with ten paths of different delay.
  return NetworkControlUpdate();
}

NetworkControlUpdate MultipathNetworkController::OnNetworkStateEstimate(
    NetworkStateEstimate) {
  return NetworkControlUpdate();
}

MultipathNetworkControllerFactory::~MultipathNetworkControllerFactory() =
    default;

std::unique_ptr<NetworkControllerInterface>
MultipathNetworkControllerFactory::Create(NetworkControllerConfig config) {
  return std::make_unique<MultipathNetworkController>(rates_,
                                                      config.constraints);
}

TimeDelta MultipathNetworkControllerFactory::GetProcessInterval() const {
  return TimeDelta::Millis(25);
}

}  // namespace multipath
}  // namespace webrtc
