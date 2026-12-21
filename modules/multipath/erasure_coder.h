/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_ERASURE_CODER_H_
#define MODULES_MULTIPATH_ERASURE_CODER_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace webrtc {
namespace multipath {

// Systematic Reed-Solomon erasure code over GF(2^8).
//
// A protection group holds `k` media packets (unchanged on the wire) plus `m`
// parity packets. Any `m` of the `k + m` packets are enough to rebuild the
// whole group, so up to `m` arbitrary losses are repaired without a
// retransmission round trip. The code is MDS: it uses a Cauchy matrix, so
// every square sub-matrix is invertible over GF(2^8).
//
// All symbols in one group have the same length; shorter media packets have
// to be zero padded by the caller. An empty span marks an erased packet.
class ReedSolomonCoder {
 public:
  // Largest `k + m` supported by GF(2^8).
  static constexpr int kMaxGroupSize = 255;

  using Symbol = std::span<const uint8_t>;
  using MutableSymbol = std::span<uint8_t>;

  // Smallest `parity_count` for which the probability that independent
  // per-packet loss of `loss_ratio` erases more than `parity_count` packets
  // of a `media_count + parity_count` group is at most `failure_target`.
  // Never exceeds `kMaxGroupSize - media_count`.
  static int ParityCount(int media_count,
                         double loss_ratio,
                         double failure_target);

  // Produces `parity_count` symbols of the media symbol length.
  static std::vector<std::vector<uint8_t>> Encode(
      std::span<const Symbol> media,
      int parity_count);

  // Rebuilds erased media packets. `media[i]` is empty when packet `i` was
  // lost; `parity[j]` is empty when parity packet `j` was lost. On success
  // every lost media packet has been written to `restored_media[i]`, which
  // must be a writable symbol of the right length for each lost packet (the
  // entries for present packets are ignored). Returns false when the losses
  // are not recoverable (more media missing than parity present) or when an
  // unused parity packet contradicts the result.
  static bool Decode(std::span<const Symbol> media,
                     std::span<const Symbol> parity,
                     std::span<const MutableSymbol> restored_media);
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_ERASURE_CODER_H_
