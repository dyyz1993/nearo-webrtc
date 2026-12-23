/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_CLIENT_HTTP_LEASE_SERVER_H_
#define NEARO_CLIENT_HTTP_LEASE_SERVER_H_

#include <string>

#include "modules/multipath/lease_server.h"

namespace webrtc {
namespace nearo {

// The HTTP binding of the `LeaseServer` seam for clients: each call is one
// blocking loopback TCP round trip against the nearo lease server's
// contract (nearo/README.md).
//
// The calls are synchronous and take a few milliseconds on loopback;
// `LeaseClient` runs them from its `Tick`, so point the session queue's
// tick at a cadence that tolerates that (the demo ticks twice a second
// and renews once per lease lifetime).
class HttpLeaseServer : public multipath::LeaseServer {
 public:
  HttpLeaseServer(std::string host, int port, std::string token);

  multipath::LeaseCallResult RequestLease(
      const multipath::LeaseRequest& request) override;
  multipath::LeaseCallResult RenewLease(
      const std::string& lease_id) override;
  multipath::LeaseCallResult ReportUsage(
      const multipath::UsageReport& report) override;
  void ReleaseLease(const std::string& lease_id) override;

 private:
  multipath::LeaseCallResult RoundTrip(const std::string& method,
                                       const std::string& target,
                                       const std::string& body);

  std::string host_;
  int port_ = 8787;
  std::string authorization_;
};

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_CLIENT_HTTP_LEASE_SERVER_H_
