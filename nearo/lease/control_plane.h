/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_LEASE_CONTROL_PLANE_H_
#define NEARO_LEASE_CONTROL_PLANE_H_

#include "nearo/lease/http_server.h"
#include "nearo/lease/lease_store.h"
#include "nearo/lease/token_auth.h"

namespace webrtc {
namespace nearo {

// Routes an authenticated HTTP request onto the lease store and formats
// the contract's JSON (docs/multipath-control-plane.md section 4). The
// bearer token guards every /v1/* call; /healthz stays open. One access
// log line per request, through RTC_LOG - the token is never logged and
// never echoed into a response.
class ControlPlane {
 public:
  ControlPlane(LeaseStore* store, const TokenAuth* auth);

  void Handle(const HttpServer::Request& request,
              HttpServer::Response* out);

 private:
  static std::string HeaderOf(const HttpServer::Request& request,
                              const char* name);
  static int64_t NowUs();
  void Route(const HttpServer::Request& request,
             HttpServer::Response* out,
             std::string* subject);
  void RequestLease(const HttpServer::Request& request,
                    HttpServer::Response* out,
                    std::string* subject);
  void RenewLease(const std::string& lease_id, HttpServer::Response* out);
  void ReleaseLease(const std::string& lease_id, HttpServer::Response* out);
  void ReportUsage(const HttpServer::Request& request,
                   HttpServer::Response* out,
                   std::string* subject);
  void Stats(HttpServer::Response* out);
  void AccessLog(const HttpServer::Request& request,
                 const HttpServer::Response& response,
                 int64_t started_us,
                 const std::string& auth_state,
                 const std::string& subject);

  LeaseStore* const store_;
  const TokenAuth* const auth_;
};

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_LEASE_CONTROL_PLANE_H_
