/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

// The sending endpoint of the two process demo: reads a y4m file, pushes
// it through a real MultipathSession over the relay paths it leases from
// the scheduling server, and writes its per path report as JSON.

#include <cstdio>
#include <cstring>
#include <string>

#include "nearo/demo/demo_endpoint.h"

int main(int argc, char* argv[]) {
  const std::span<char*> args(argv, static_cast<size_t>(argc));
  webrtc::nearo::DemoEndpointConfig config;
  config.role = "sender";
  std::string error;
  // Args are read into these locals: the lambdas fill them by capture.
  std::string session, server_host, token, remote_ip, local_ip, source,
      report;
  int server_port = 8787, fps = 60, duration_ms = 30000;
  int local_port_base = 41024, want = 10, stats_interval_ms = 1000;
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
  text_of("session", &config.session_id);
  text_of("session", &session);
  text_of("remote_ip", &remote_ip);
  text_of("local_ip", &local_ip);
  text_of("server", &server_host);
  number_of("server_port", &server_port);
  text_of("token", &token);
  text_of("token_file", &token);
  text_of("source", &source);
  text_of("report", &report);
  number_of("fps", &fps);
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
  if (source.empty()) {
    std::fprintf(stderr, "usage: nearo_sender --source=video.y4m "
                         "--token=T --session=ID [options]\n"
                         "  --log=off|info|verbose --log_file=<path>\n");
    return 2;
  }
  config.session_id = session;
  config.server_host = server_host;
  config.server_port = server_port;
  config.token = token;
  config.y4m_path = source;
  config.report_path = report;
  config.fps = fps;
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
    std::fprintf(stderr, "sender failed: %s\n", run_error.c_str());
    return 1;
  }
  std::printf("%s\n", report_json.c_str());
  return 0;
}
