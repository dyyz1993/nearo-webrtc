/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_DEMO_DEMO_ENDPOINT_H_
#define NEARO_DEMO_DEMO_ENDPOINT_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "modules/multipath/path_pool.h"
#include "modules/multipath/path_session.h"

namespace webrtc {
namespace nearo {

// One endpoint of the two process demo: builds a MultipathSession over
// real UDP sockets, leases its relay paths from the scheduling server,
// and runs a real video pipeline (capture -> encode -> RTP on the
// sender; RTP -> reassemble -> decode -> display stats on the receiver).
//
// Both processes share this class; `role` decides what is built. The
// JSON each side writes at the end carries the per path byte counters,
// the measured RTTs and, on the receiver, the per path contribution to
// the received bytes and the display fps.
struct DemoEndpointConfig {
  std::string role = "sender";  // "sender" | "receiver"
  // The lease server.
  std::string server_host = "127.0.0.1";
  int server_port = 8787;
  std::string token;
  // Both processes pass the same session id: the server pairs the two
  // roles onto one path set.
  std::string session_id = "demo";
  // UDP path endpoints. The relay advertises `remote_ip:port`; this side
  // binds `local_port_base + 2i` (sender) - the two sides must not share
  // a port block, or the relay learns one address per port.
  std::string local_ip = "127.0.0.1";
  std::string remote_ip = "127.0.0.1";
  int local_port_base = 41024;
  int64_t duration_ms = 30000;
  // Sender only: the y4m input file and the capture rate.
  std::string y4m_path;
  int fps = 60;
  // Receiver only: where the displayed frames go (960x540 y4m), at
  // `dump_fps`; empty disables the dump.
  std::string dump_path;
  int dump_fps = 10;
  // Where the JSON report goes.
  std::string report_path;
  // 0 silences the per second stdout lines.
  int stats_interval_ms = 1000;
  // Requested number of relay paths.
  int want_paths = 10;
};

// Runs one endpoint to the end of its duration and returns its report as
// JSON text. Returns false when the pipeline never produced a frame (the
// reason is in `error`).
bool RunDemoEndpoint(const DemoEndpointConfig& config,
                     std::string* report_json,
                     std::string* error);

// Log switches of the demo processes: `level_name` is "off" (the default:
// warnings only, on stderr), "info" or "verbose" ("NEARO_TRACE=1" in the
// environment reads as "verbose"). `file_path` routes every log line to
// that file, flushed per line, so a run killed hard still leaves its
// estimate traces behind; stderr keeps the warnings. False when the file
// cannot be opened (the reason in `error`); the level still applies then.
bool ApplyDemoLogOptions(const std::string& level_name,
                         const std::string& file_path,
                         std::string* error);

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_DEMO_DEMO_ENDPOINT_H_
