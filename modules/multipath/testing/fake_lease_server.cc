/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/testing/fake_lease_server.h"

namespace webrtc {
namespace multipath {
namespace testing {

void FakeLeaseServer::EnqueueResult(LeaseCallResult result) {
  script_.push_back(std::move(result));
}

void FakeLeaseServer::SetDefaultResult(LeaseCallResult result) {
  default_result_ = std::move(result);
}

void FakeLeaseServer::SetLease(LeaseResponse lease) {
  lease_ = std::move(lease);
  LeaseCallResult ok;
  ok.code = LeaseCallResult::Code::kOk;
  ok.lease = lease_;
  default_result_ = ok;
}

LeaseCallResult FakeLeaseServer::PopOrDefault() {
  if (!script_.empty()) {
    LeaseCallResult result = std::move(script_.front());
    script_.pop_front();
    if (result.code == LeaseCallResult::Code::kOk && result.lease.paths.empty() &&
        result.lease.lease_id.empty()) {
      result.lease = lease_;  // A scripted kOk without a body serves the set lease.
    }
    return result;
  }
  return default_result_;
}

LeaseCallResult FakeLeaseServer::RequestLease(const LeaseRequest& request) {
  requests_.push_back(request);
  return PopOrDefault();
}

LeaseCallResult FakeLeaseServer::RenewLease(const std::string& lease_id) {
  renewals_.push_back(lease_id);
  return PopOrDefault();
}

LeaseCallResult FakeLeaseServer::ReportUsage(const UsageReport& report) {
  usage_reports_.push_back(report);
  return PopOrDefault();
}

void FakeLeaseServer::ReleaseLease(const std::string& lease_id) {
  releases_.push_back(lease_id);
}

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc
