/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

// The receiving endpoint of the two process demo: receives the session's
// media over the relay paths the lease paired with the sender, decodes
// and displays it (stats + optional y4m dump), prints live stats once a
// second and its per path report as JSON.

#include <cstdio>
#include <string>

#include "nearo/demo/demo_endpoint.h"

int main(int argc, char* argv[]) {
  const std::span<char*> args(argv, static_cast<size_t>(argc));
  webrtc::nearo::DemoEndpointConfig config;
  config.role = "receiver";
  config.local_port_base = 41088;
  std::string session, server_host, token, remote_ip, local_ip, report,
      dump;
  int server_port = 8787, duration_ms = 30000;
  int local_port_base = 41088, want = 10, stats_interval_ms = 1000;
  int dump_fps = 10;
  auto number_of = [&](const std::string& name, int* out) {
    const std::string flag = "--" + name + "=";
    for (size_t i = 1; i < args.size(); ++i) {
      const std::string arg = args[i];
      if (arg.rfind(flag, 0) == 0) {
        *out = std::atoi(arg.substr(flag.size()).c_str());
      }
    }
  };
  auto text_of = [&](const std::string& name, std::string* out) {
    const std::string flag = "--" + name + "=";
    for (size_t i = 1; i < args.size(); ++i) {
      const std::string arg = args[i];
      if (arg.rfind(flag, 0) == 0) {
        *out = arg.substr(flag.size());
      }
    }
  };
  text_of("session", &session);
  text_of("remote_ip", &remote_ip);
  text_of("local_ip", &local_ip);
  text_of("server", &server_host);
  number_of("server_port", &server_port);
  text_of("token", &token);
  text_of("token_file", &token);
  text_of("report", &report);
  text_of("dump", &dump);
  number_of("dump_fps", &dump_fps);
  number_of("duration_ms", &duration_ms);
  number_of("local_port_base", &local_port_base);
  number_of("want", &want);
  number_of("stats_interval_ms", &stats_interval_ms);
  std::string log_level, log_file;
  text_of("log", &log_level);
  text_of("log_file", &log_file);
  {
    std::string log_error;
    if (!webrtc::nearo::ApplyDemoLogOptions(log_level, log_file,
                                            &log_error)) {
      std::fprintf(stderr, "%s\n", log_error.c_str());
      return 2;
    }
  }
  config.session_id = session;
  config.server_host = server_host;
  config.server_port = server_port;
  config.token = token;
  config.report_path = report;
  config.dump_path = dump;
  config.dump_fps = dump_fps;
  config.duration_ms = duration_ms;
  config.local_port_base = local_port_base;
  config.want_paths = want;
  config.stats_interval_ms = stats_interval_ms;
  if (!remote_ip.empty()) {
    config.remote_ip = remote_ip;
  }
  if (!local_ip.empty()) {
    config.local_ip = local_ip;
  }
  std::string report_json;
  std::string run_error;
  if (!webrtc::nearo::RunDemoEndpoint(config, &report_json, &run_error)) {
    std::fprintf(stderr, "receiver failed: %s\n", run_error.c_str());
    return 1;
  }
  std::printf("%s\n", report_json.c_str());
  return 0;
}
