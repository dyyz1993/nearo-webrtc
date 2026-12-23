/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_LEASE_SERVER_H_
#define MODULES_MULTIPATH_LEASE_SERVER_H_

#include "modules/multipath/lease_types.h"

namespace webrtc {
namespace multipath {

// Result of one control plane call. The codes mirror the HTTP outcomes the
// contract defines, so a binding can map them without translation: 200 is
// `kOk`, 404 is `kNotFound`, 5xx is `kServerError`, anything that never got
// an answer is `kUnavailable` or `kTimeout`, and an answer the client could
// not parse is `kMalformed`.
struct LeaseCallResult {
  enum class Code {
    kOk,
    kUnavailable,  // The server is unreachable: degrade, no quota.
    kNotFound,     // The lease is gone: re-request, never retry into it.
    kServerError,
    kTimeout,
    kMalformed,
  };

  Code code = Code::kUnavailable;
  // The (re)newed lease, for `kOk` of `RequestLease` and `RenewLease`.
  LeaseResponse lease;
};

// Transport seam to the scheduling server. Like `PathLink`, this abstract
// class is all the module sees of the network: the real HTTPS/gRPC binding
// is provided by the caller outside the module, and the tests use the fake
// in testing/fake_lease_server.h.
//
// The methods are synchronous. `LeaseClient` calls them from its `Tick`, so
// whoever drives the tick decides the threading; a binding that must not
// block the calling queue wraps its HTTP round trip behind its own
// dispatcher and keeps this interface quick.
class LeaseServer {
 public:
  virtual ~LeaseServer() = default;

  // POST /v1/leases: pull a batch of candidates with their quotas.
  virtual LeaseCallResult RequestLease(const LeaseRequest& request) = 0;
  // POST /v1/leases/{lease_id}/renew: may return adjusted quotas and a
  // different path set.
  virtual LeaseCallResult RenewLease(const std::string& lease_id) = 0;
  // POST /v1/usage: report one window of per path usage. `kNotFound` here
  // means the server lost the lease; the client re-requests instead of
  // retrying into the dead lease.
  virtual LeaseCallResult ReportUsage(const UsageReport& report) = 0;
  // DELETE /v1/leases/{lease_id}: normal teardown. Fire and forget - the
  // caller does not wait for a result, and the server recovers a lease it
  // never sees by its TTL.
  virtual void ReleaseLease(const std::string& lease_id) = 0;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_LEASE_SERVER_H_
