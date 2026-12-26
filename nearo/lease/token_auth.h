/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_LEASE_TOKEN_AUTH_H_
#define NEARO_LEASE_TOKEN_AUTH_H_

#include <string>

namespace webrtc {
namespace nearo {

// The bearer token of the control plane, loaded once at startup.
class TokenAuth {
 public:
  // Reads the token from `path` (one line, whitespace trimmed). Returns an
  // empty token when the file cannot be read - the server then rejects
  // every call, and refuses to start.
  static TokenAuth FromFile(const std::string& path);

  // True when `header` carries this token in `Authorization: Bearer <t>`
  // form. The comparison is constant time in the token length: it folds
  // the byte-wise xor of the candidate and the secret and returns false
  // only once at the end, so timing leaks neither the token nor the
  // position of the first difference.
  bool Authorize(const std::string& header) const;

  bool loaded() const { return !token_.empty(); }
  const std::string& token() const { return token_; }

  // Tests only: set the secret without a file.
  void SetForTest(const std::string& token) { token_ = token; }

 private:
  std::string token_;
};

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_LEASE_TOKEN_AUTH_H_
