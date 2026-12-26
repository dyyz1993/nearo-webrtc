/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

// The nearo scheduling / relay server: one process, one thread, one poll
// loop over the control plane's TCP connections and the media relay's UDP
// ports.
//
//   nearo_lease_server --config /etc/nearo/lease-server.conf
//
// The config file, the HTTP contract and the deployment pieces are
// documented in nearo/README.md.

#include <poll.h>
#include <signal.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "nearo/lease/config.h"
#include "nearo/lease/control_plane.h"
#include "nearo/lease/http_server.h"
#include "nearo/lease/lease_store.h"
#include "nearo/lease/relay.h"
#include "nearo/lease/token_auth.h"
#include "rtc_base/logging.h"
#include "rtc_base/log_sinks.h"

namespace webrtc {
namespace nearo {
namespace {

std::atomic<bool> g_running{true};

void StopOnSignal(int) {
  g_running = false;
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

LoggingSeverity LogLevelOf(const std::string& name, bool* ok) {
  *ok = true;
  if (name == "verbose") {
    return LS_VERBOSE;
  }
  if (name == "info") {
    return LS_INFO;
  }
  if (name == "warning") {
    return LS_WARNING;
  }
  if (name == "error") {
    return LS_ERROR;
  }
  *ok = false;
  return LS_INFO;
}

}  // namespace
}  // namespace nearo
}  // namespace webrtc

int main(int argc, char* argv[]) {
  // argv is an unchecked array; wrap it once (-Wunsafe-buffer-usage).
  const std::span<char*> args(argv, static_cast<size_t>(argc));
  std::string config_path;
  for (size_t i = 1; i < args.size(); ++i) {
    const std::string arg = args[i];
    const std::string prefix = "--config=";
    if (arg.rfind(prefix, 0) == 0) {
      config_path = arg.substr(prefix.size());
    }
  }
  if (config_path.empty()) {
    std::fprintf(stderr,
                 "usage: nearo_lease_server --config=/path/lease-server.conf\n");
    return 2;
  }
  std::string error;
  const auto config_opt =
      webrtc::nearo::LeaseServerConfig::FromFile(config_path, &error);
  if (!config_opt.has_value()) {
    std::fprintf(stderr, "config error: %s\n", error.c_str());
    return 2;
  }
  const webrtc::nearo::LeaseServerConfig config = *config_opt;
  const webrtc::nearo::TokenAuth auth =
      webrtc::nearo::TokenAuth::FromFile(config.token_file);
  if (!auth.loaded()) {
    std::fprintf(stderr, "cannot read token file '%s'\n",
                 config.token_file.c_str());
    return 2;
  }

  bool level_ok = false;
  const webrtc::LoggingSeverity level =
      webrtc::nearo::LogLevelOf(config.log_level, &level_ok);
  if (!level_ok) {
    std::fprintf(stderr, "log_level must be verbose, info, warning or "
                         "error, not '%s'\n",
                 config.log_level.c_str());
    return 2;
  }
  webrtc::LogMessage::LogToDebug(level);
  webrtc::LogMessage::LogTimestamps();
  const auto log_sink = std::make_unique<webrtc::FileRotatingLogSink>(
      config.log_dir, "lease_server", config.log_max_bytes,
      config.log_files);
  if (!log_sink->Init()) {
    std::fprintf(stderr, "cannot open log dir '%s'\n",
                 config.log_dir.c_str());
    return 2;
  }
  // The access log is the operator's evidence of the control plane's
  // work; a request answered must be in the file when the response is
  // on the wire, not when the buffer happens to fill. A few lines a
  // second make the per line flush cost nothing.
  log_sink->DisableBuffering();
  webrtc::LogMessage::AddLogToStream(log_sink.get(), level);

  RTC_LOG(LS_INFO) << "nearo lease server starting: listen "
                   << config.listen << ":" << config.port
                   << ", relay " << (config.relay_enabled ? "on" : "off")
                   << " " << config.relay_listen << ":"
                   << config.relay_port_min << "-"
                   << config.relay_port_max << ", advertise '"
                   << (config.relay_endpoint_advertise.empty()
                           ? config.relay_listen
                           : config.relay_endpoint_advertise)
                   << "', quota " << config.path_quota_kbps
                   << " kbps/path, ttl " << config.lease_ttl_ms
                   << " ms, max sessions " << config.max_sessions
                   << ", log " << config.log_dir << " ("
                   << config.log_level << ")";

  webrtc::nearo::LeaseStore::Config store_config;
  store_config.path_quota_kbps = config.path_quota_kbps;
  store_config.lease_ttl_ms = config.lease_ttl_ms;
  store_config.max_sessions = config.max_sessions;
  store_config.relay_port_min = config.relay_port_min;
  store_config.relay_port_max = config.relay_port_max;
  store_config.relay_endpoint =
      config.relay_endpoint_advertise.empty() ? config.relay_listen
                                              : config.relay_endpoint_advertise;
  webrtc::nearo::LeaseStore store(store_config);

  webrtc::nearo::RelayServer relay;
  if (config.relay_enabled) {
    if (!relay.Start(config.relay_listen, config.relay_port_min,
                     config.relay_port_max, &error)) {
      RTC_LOG(LS_ERROR) << "relay: " << error;
      std::fprintf(stderr, "relay error: %s\n", error.c_str());
      return 1;
    }
  }

  webrtc::nearo::ControlPlane control(&store, &auth);
  webrtc::nearo::HttpServer http(
      [&control](const webrtc::nearo::HttpServer::Request& request,
                 webrtc::nearo::HttpServer::Response* response) {
        control.Handle(request, response);
      });
  if (!http.Start(config.listen, config.port, &error)) {
    RTC_LOG(LS_ERROR) << "http: " << error;
    std::fprintf(stderr, "http error: %s\n", error.c_str());
    return 1;
  }

  ::signal(SIGINT, webrtc::nearo::StopOnSignal);
  ::signal(SIGTERM, webrtc::nearo::StopOnSignal);

  RTC_LOG(LS_INFO) << "nearo lease server listening on " << config.listen
                   << ":" << config.port;

  int64_t last_sweep_ms = webrtc::nearo::NowMs();
  while (webrtc::nearo::g_running) {
    std::vector<pollfd> fds = http.fds();
    const std::vector<pollfd> relay_fds = relay.fds();
    fds.insert(fds.end(), relay_fds.begin(), relay_fds.end());
    const int ready =
        ::poll(fds.data(), static_cast<nfds_t>(fds.size()), 500);
    const int64_t now_ms = webrtc::nearo::NowMs();
    if (ready > 0) {
      for (const pollfd& event : fds) {
        if (event.revents != 0) {
          http.OnPollEvent(event, now_ms);
          relay.OnPollEvent(event);
        }
      }
    }
    if (now_ms - last_sweep_ms >= 1000) {
      store.SweepExpired(now_ms);
      http.CloseIdle(now_ms);
      last_sweep_ms = now_ms;
    }
  }

  RTC_LOG(LS_INFO) << "nearo lease server stopped ("
                   << http.requests() << " requests served)";
  http.Stop();
  relay.Stop();
  return 0;
}
