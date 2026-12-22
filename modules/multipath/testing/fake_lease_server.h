/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_TESTING_FAKE_LEASE_SERVER_H_
#define MODULES_MULTIPATH_TESTING_FAKE_LEASE_SERVER_H_

#include <deque>
#include <string>
#include <vector>

#include "modules/multipath/lease_server.h"

namespace webrtc {
namespace multipath {
namespace testing {

// Scripted `LeaseServer` for the tests of everything that talks to the
// control plane. No sockets: the answers are queued in the test and the
// calls are recorded for its assertions.
class FakeLeaseServer : public LeaseServer {
 public:
  // Result the next call returns. The script is one queue across all call
  // kinds, so a test can script "500, then 500, then ok" in order.
  void EnqueueResult(LeaseCallResult result);
  // What a call returns when the script is empty. Default: kOk with the
  // lease set below (or an empty, invalid one when none was set - which is
  // what validation tests are for).
  void SetDefaultResult(LeaseCallResult result);
  // Convenience: default kOk returning `lease` for renewals and requests.
  void SetLease(LeaseResponse lease);

  LeaseCallResult RequestLease(const LeaseRequest& request) override;
  LeaseCallResult RenewLease(const std::string& lease_id) override;
  LeaseCallResult ReportUsage(const UsageReport& report) override;
  void ReleaseLease(const std::string& lease_id) override;

  // Everything the client did, in call order.
  const std::vector<LeaseRequest>& requests() const { return requests_; }
  const std::vector<std::string>& renewals() const { return renewals_; }
  const std::vector<UsageReport>& usage_reports() const {
    return usage_reports_;
  }
  const std::vector<std::string>& releases() const { return releases_; }

 private:
  LeaseCallResult PopOrDefault();

  std::deque<LeaseCallResult> script_;
  LeaseCallResult default_result_;
  LeaseResponse lease_;
  std::vector<LeaseRequest> requests_;
  std::vector<std::string> renewals_;
  std::vector<UsageReport> usage_reports_;
  std::vector<std::string> releases_;
};

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_TESTING_FAKE_LEASE_SERVER_H_
