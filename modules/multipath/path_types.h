/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_TYPES_H_
#define MODULES_MULTIPATH_PATH_TYPES_H_

#include <string>
#include <vector>

namespace webrtc {
namespace multipath {

inline constexpr int kMinPathBandwidthKbps = 2000;
inline constexpr int kMaxPathBandwidthKbps = 10000;
inline constexpr int kCandidatePathCount = 20;
inline constexpr int kSelectedPathCount = 10;
// Peak transmitted bitrate of the 4k step: what media, parity and
// retransmissions together may put on the wire over a send window, keyframe
// included. Not an encoder target by itself - senders price their overhead
// into it (quality_policy.h, MediaKbpsForTransmittedPeak).
inline constexpr int kMax4kPeakBitrateKbps = 40000;

enum class PathState {
  kCandidate,
  kSelected,
  kActive,
  kUnstable,
  kRejected,
};

// Loss based stability is trusted from this many updates of a path's
// filtered loss; the controllers that do their own filtering pass the
// count, and a caller that feeds an already steady measurement passes the
// sentinel.
constexpr int kLossAlwaysTrusted = 1 << 30;

struct PathMetrics {
  std::string id;
  int rtt_ms = 0;
  double loss_ratio = 0.0;
  int jitter_ms = 0;
  int bandwidth_kbps = 0;
  bool feedback_alive = true;
  // Updates of the filtered loss this measurement has had. The first
  // windows of a path are short and noisy; a young measurement must not
  // evict on its own.
  int loss_ema_updates = kLossAlwaysTrusted;
};

struct PathDecision {
  PathMetrics metrics;
  PathState state = PathState::kCandidate;
  std::string reason;
};

struct SelectionResult {
  std::vector<PathDecision> selected;
  std::vector<PathDecision> rejected;
  int rtt_span_ms = 0;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_TYPES_H_
