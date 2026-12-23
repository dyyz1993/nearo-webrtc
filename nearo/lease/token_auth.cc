/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/lease/token_auth.h"

#include <cstdint>
#include <fstream>

namespace webrtc {
namespace nearo {
namespace {

std::string ReadOneLine(const std::string& path) {
  std::ifstream file(path);
  if (!file) {
    return std::string();
  }
  std::string line;
  std::getline(file, line);
  // Trim trailing whitespace the editor may have left (and a CRLF).
  while (!line.empty() &&
         (line.back() == '\n' || line.back() == '\r' || line.back() == ' ' ||
          line.back() == '\t')) {
    line.pop_back();
  }
  return line;
}

constexpr char kBearerPrefix[] = "Bearer ";

}  // namespace

TokenAuth TokenAuth::FromFile(const std::string& path) {
  TokenAuth auth;
  auth.token_ = ReadOneLine(path);
  return auth;
}

bool TokenAuth::Authorize(const std::string& header) const {
  if (token_.empty() || header.size() <= sizeof(kBearerPrefix) - 1) {
    return false;
  }
  if (header.compare(0, sizeof(kBearerPrefix) - 1, kBearerPrefix) != 0) {
    return false;
  }
  const std::string candidate =
      header.substr(sizeof(kBearerPrefix) - 1);
  // Constant time in the token length: fold the byte differences and
  // decide once. Length differences still leak the length (the loop is
  // over the candidate), which is not a secret.
  uint8_t diff = static_cast<uint8_t>(candidate.size()) ^
                 static_cast<uint8_t>(token_.size());
  const size_t span = candidate.size() < token_.size() ? candidate.size()
                                                       : token_.size();
  for (size_t i = 0; i < span; ++i) {
    diff |= static_cast<uint8_t>(candidate[i]) ^
            static_cast<uint8_t>(token_[i]);
  }
  return diff == 0;
}

}  // namespace nearo
}  // namespace webrtc
