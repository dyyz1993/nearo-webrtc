/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_LEASE_CONFIG_H_
#define NEARO_LEASE_CONFIG_H_

#include <optional>
#include <string>

namespace webrtc {
namespace nearo {

// Configuration of the lease server, parsed from a `key = value` text file
// (see deploy/lease-server.conf.example). Unknown keys are an error: a
// config file that spells a knob wrong must not start a server that
// silently runs without it.
struct LeaseServerConfig {
  // HTTP control plane.
  std::string listen = "127.0.0.1";
  int port = 8787;

  // Bearer token of every /v1/* call. The file holds one line.
  std::string token_file;

  // Logging.
  std::string log_dir = "./log";
  std::string log_level = "info";  // verbose|info|warning|error
  int log_max_bytes = 10485760;
  int log_files = 5;

  // Media relay.
  bool relay_enabled = true;
  std::string relay_listen = "127.0.0.1";
  int relay_port_min = 40000;
  int relay_port_max = 40031;
  // Address written into the leases (may differ from the bind address
  // behind NAT or a container boundary). Empty: same as `relay_listen`.
  std::string relay_endpoint_advertise;

  // Leases.
  int path_quota_kbps = 10000;
  int64_t lease_ttl_ms = 30000;
  int max_sessions = 1000;

  // Parses `path`, filling the fields the file sets. Returns nullopt and
  // the reason when the file cannot be read or a line is not understood.
  static std::optional<LeaseServerConfig> FromFile(const std::string& path,
                                                   std::string* error);
};

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_LEASE_CONFIG_H_
