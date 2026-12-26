/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/lease/config.h"

#include <cctype>
#include <cstdlib>
#include <fstream>

namespace webrtc {
namespace nearo {
namespace {

std::string Trim(const std::string& value) {
  size_t begin = 0;
  size_t end = value.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1]))) {
    --end;
  }
  return value.substr(begin, end - begin);
}

}  // namespace

std::optional<LeaseServerConfig> LeaseServerConfig::FromFile(
    const std::string& path,
    std::string* error) {
  std::ifstream file(path);
  if (!file) {
    if (error != nullptr) {
      *error = "cannot open config file '" + path + "'";
    }
    return std::nullopt;
  }
  LeaseServerConfig config;
  std::string line;
  int line_number = 0;
  while (std::getline(file, line)) {
    ++line_number;
    const std::string trimmed = Trim(line);
    if (trimmed.empty() || trimmed[0] == '#') {
      continue;
    }
    const size_t equals = trimmed.find('=');
    if (equals == std::string::npos) {
      if (error != nullptr) {
        *error = "config line " + std::to_string(line_number) +
                 ": expected 'key = value'";
      }
      return std::nullopt;
    }
    const std::string key = Trim(trimmed.substr(0, equals));
    const std::string value = Trim(trimmed.substr(equals + 1));
    if (key == "listen") {
      config.listen = value;
    } else if (key == "port") {
      config.port = std::atoi(value.c_str());
    } else if (key == "token_file") {
      config.token_file = value;
    } else if (key == "log_dir") {
      config.log_dir = value;
    } else if (key == "log_level") {
      config.log_level = value;
    } else if (key == "log_max_bytes") {
      config.log_max_bytes = std::atoi(value.c_str());
    } else if (key == "log_files") {
      config.log_files = std::atoi(value.c_str());
    } else if (key == "relay_enabled") {
      config.relay_enabled = value == "true" || value == "1";
    } else if (key == "relay_listen") {
      config.relay_listen = value;
    } else if (key == "relay_port_min") {
      config.relay_port_min = std::atoi(value.c_str());
    } else if (key == "relay_port_max") {
      config.relay_port_max = std::atoi(value.c_str());
    } else if (key == "relay_endpoint_advertise") {
      config.relay_endpoint_advertise = value;
    } else if (key == "path_quota_kbps") {
      config.path_quota_kbps = std::atoi(value.c_str());
    } else if (key == "lease_ttl_ms") {
      config.lease_ttl_ms = std::atoll(value.c_str());
    } else if (key == "max_sessions") {
      config.max_sessions = std::atoi(value.c_str());
    } else {
      if (error != nullptr) {
        *error = "config line " + std::to_string(line_number) +
                 ": unknown key '" + key + "'";
      }
      return std::nullopt;
    }
  }
  if (config.token_file.empty()) {
    if (error != nullptr) {
      *error = "token_file is required";
    }
    return std::nullopt;
  }
  if (config.port <= 0 || config.port > 65535) {
    if (error != nullptr) {
      *error = "port must be in [1, 65535]";
    }
    return std::nullopt;
  }
  if (config.relay_enabled &&
      (config.relay_port_min <= 0 || config.relay_port_max <= 0 ||
       config.relay_port_min > config.relay_port_max)) {
    if (error != nullptr) {
      *error = "relay_port_min must be <= relay_port_max, both positive";
    }
    return std::nullopt;
  }
  if (config.path_quota_kbps <= 0) {
    if (error != nullptr) {
      *error = "path_quota_kbps must be positive";
    }
    return std::nullopt;
  }
  if (config.lease_ttl_ms <= 0) {
    if (error != nullptr) {
      *error = "lease_ttl_ms must be positive";
    }
    return std::nullopt;
  }
  return config;
}

}  // namespace nearo
}  // namespace webrtc
