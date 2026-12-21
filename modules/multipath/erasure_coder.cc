/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/erasure_coder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

#include "rtc_base/checks.h"

namespace webrtc {
namespace multipath {
namespace {

using MutableSymbol = ReedSolomonCoder::MutableSymbol;
using Symbol = ReedSolomonCoder::Symbol;

// GF(2^8) with the field polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11D).
struct GaloisField {
  GaloisField() {
    int x = 1;
    for (int i = 0; i < 255; ++i) {
      exp[i] = static_cast<uint8_t>(x);
      log[x] = static_cast<uint8_t>(i);
      x <<= 1;
      if (x & 0x100) {
        x ^= 0x11d;
      }
    }
    for (int i = 255; i < 510; ++i) {
      exp[i] = exp[i - 255];
    }
    for (size_t a = 0; a < 256; ++a) {
      mul[a][0] = 0;
      mul[0][a] = 0;
    }
    for (size_t a = 1; a < 256; ++a) {
      for (size_t b = 1; b < 256; ++b) {
        mul[a][b] = exp[log[a] + log[b]];
      }
    }
  }

  std::array<uint8_t, 510> exp{};
  std::array<uint8_t, 256> log{};
  // 64 KiB lookup table: the encode loop is one table load and one XOR per
  // byte, which keeps parity generation for a 4K frame in the low
  // single-digit milliseconds.
  std::array<std::array<uint8_t, 256>, 256> mul{};
};

const GaloisField& Gf() {
  static const GaloisField field;
  return field;
}

uint8_t Multiply(uint8_t a, uint8_t b) {
  return Gf().mul[a][b];
}

uint8_t Inverse(uint8_t a) {
  RTC_DCHECK_NE(a, 0);
  return Gf().exp[255 - Gf().log[a]];
}

// Cauchy matrix entry for parity row `row` and media column `column` of a
// group with `parity_count` parity packets:
// 1 / (x ^ y) with x = row and y = parity_count + column.
// The x values and y values never overlap, so every square sub-matrix is
// invertible.
uint8_t Coefficient(int row, int column, int parity_count) {
  return Inverse(static_cast<uint8_t>(row) ^
                 static_cast<uint8_t>(parity_count + column));
}

// dst ^= a * src
void MultiplyAdd(MutableSymbol dst, Symbol src, uint8_t a) {
  RTC_DCHECK_EQ(dst.size(), src.size());
  if (a == 0) {
    return;
  }
  if (a == 1) {
    for (size_t i = 0; i < src.size(); ++i) {
      dst[i] ^= src[i];
    }
    return;
  }
  const std::array<uint8_t, 256>& row = Gf().mul[a];
  for (size_t i = 0; i < src.size(); ++i) {
    dst[i] ^= row[src[i]];
  }
}

}  // namespace

int ReedSolomonCoder::ParityCount(int media_count,
                                  double loss_ratio,
                                  double failure_target) {
  RTC_DCHECK_GT(media_count, 0);
  RTC_DCHECK_GE(loss_ratio, 0.0);
  const int limit = kMaxGroupSize - media_count;
  if (loss_ratio <= 0.0) {
    return 0;
  }
  if (loss_ratio >= 1.0) {
    return limit;
  }
  // P(losses <= m) for Binomial(k + m, p), summed term by term from the
  // zero-loss term. Powers and binomial coefficients are rolled forward so
  // the whole search costs O(limit) multiplications.
  const double q = 1.0 - loss_ratio;
  for (int m = 1; m <= limit; ++m) {
    const int n = media_count + m;
    double choose = 1.0;
    double loss_pow = 1.0;
    double keep_pow = std::pow(q, n);
    double cdf = keep_pow;
    for (int i = 1; i <= m; ++i) {
      choose *= static_cast<double>(n - i + 1) / i;
      loss_pow *= loss_ratio;
      keep_pow /= q;
      cdf += choose * loss_pow * keep_pow;
    }
    if (1.0 - cdf <= failure_target) {
      return m;
    }
  }
  return limit;
}

std::vector<std::vector<uint8_t>> ReedSolomonCoder::Encode(
    std::span<const Symbol> media,
    int parity_count) {
  const size_t k = media.size();
  RTC_DCHECK_LE(static_cast<int>(k) + parity_count, kMaxGroupSize);
  const size_t symbol_length = k > 0 ? media[0].size() : 0;
  std::vector<std::vector<uint8_t>> parity;
  parity.reserve(std::max(0, parity_count));
  for (int j = 0; j < parity_count; ++j) {
    parity.emplace_back(symbol_length, 0);
    MutableSymbol dst(parity.back());
    for (size_t i = 0; i < k; ++i) {
      RTC_DCHECK_EQ(media[i].size(), symbol_length);
      MultiplyAdd(dst, media[i],
                  Coefficient(j, static_cast<int>(i), parity_count));
    }
  }
  return parity;
}

bool ReedSolomonCoder::Decode(std::span<const Symbol> media,
                              std::span<const Symbol> parity,
                              std::span<const MutableSymbol> restored_media) {
  const size_t k = media.size();
  const size_t m = parity.size();
  const int parity_count = static_cast<int>(m);
  RTC_DCHECK_EQ(restored_media.size(), k);
  RTC_DCHECK_LE(static_cast<int>(k + m), kMaxGroupSize);

  std::vector<size_t> missing;
  std::vector<size_t> known;
  for (size_t i = 0; i < k; ++i) {
    if (media[i].empty()) {
      missing.push_back(i);
      RTC_DCHECK(!restored_media[i].empty());
    } else {
      known.push_back(i);
    }
  }
  const size_t e = missing.size();
  if (e == 0) {
    return true;
  }
  // One spare parity row, when there is one, verifies the repair.
  std::vector<size_t> parity_rows;
  for (size_t j = 0; j < m && parity_rows.size() < e + 1; ++j) {
    if (!parity[j].empty()) {
      parity_rows.push_back(j);
    }
  }
  if (parity_rows.size() < e) {
    return false;
  }
  const size_t symbol_length = parity[parity_rows.front()].size();

  // syndrome[a] = parity[row_a] XOR sum over known media of C[row_a][i] * m_i
  // matrix[a][b]  = C[row_a][missing[b]]
  std::vector<std::vector<uint8_t>> syndrome(e);
  std::vector<std::vector<uint8_t>> matrix(e, std::vector<uint8_t>(e));
  for (size_t a = 0; a < e; ++a) {
    const int row = static_cast<int>(parity_rows[a]);
    syndrome[a].assign(parity[parity_rows[a]].begin(),
                       parity[parity_rows[a]].end());
    for (size_t i : known) {
      MultiplyAdd(syndrome[a], media[i],
                  Coefficient(row, static_cast<int>(i), parity_count));
    }
    for (size_t b = 0; b < e; ++b) {
      matrix[a][b] =
          Coefficient(row, static_cast<int>(missing[b]), parity_count);
    }
  }

  // Invert `matrix` with Gauss-Jordan elimination over GF(2^8).
  std::vector<std::vector<uint8_t>> inverse(e, std::vector<uint8_t>(e, 0));
  for (size_t a = 0; a < e; ++a) {
    inverse[a][a] = 1;
  }
  for (size_t col = 0; col < e; ++col) {
    size_t pivot = col;
    while (pivot < e && matrix[pivot][col] == 0) {
      ++pivot;
    }
    if (pivot == e) {
      return false;
    }
    if (pivot != col) {
      std::swap(matrix[pivot], matrix[col]);
      std::swap(inverse[pivot], inverse[col]);
    }
    const uint8_t scale = Inverse(matrix[col][col]);
    for (size_t c = 0; c < e; ++c) {
      matrix[col][c] = Multiply(matrix[col][c], scale);
      inverse[col][c] = Multiply(inverse[col][c], scale);
    }
    for (size_t r = 0; r < e; ++r) {
      if (r == col) {
        continue;
      }
      const uint8_t factor = matrix[r][col];
      if (factor == 0) {
        continue;
      }
      for (size_t c = 0; c < e; ++c) {
        matrix[r][c] ^= Multiply(factor, matrix[col][c]);
        inverse[r][c] ^= Multiply(factor, inverse[col][c]);
      }
    }
  }

  // restored[missing[b]] = sum over a of inverse[b][a] * syndrome[a]
  for (size_t b = 0; b < e; ++b) {
    MutableSymbol dst = restored_media[missing[b]];
    std::fill(dst.begin(), dst.end(), 0);
    for (size_t a = 0; a < e; ++a) {
      MultiplyAdd(dst, syndrome[a], inverse[b][a]);
    }
  }

  if (parity_rows.size() <= e) {
    return true;
  }
  // Confirm the repair against a parity packet that was not used.
  const int spare = static_cast<int>(parity_rows[e]);
  std::vector<uint8_t> check(symbol_length, 0);
  MutableSymbol check_span(check);
  for (size_t i : known) {
    MultiplyAdd(check_span, media[i],
                Coefficient(spare, static_cast<int>(i), parity_count));
  }
  for (size_t b = 0; b < e; ++b) {
    MultiplyAdd(check_span, restored_media[missing[b]],
                Coefficient(spare, static_cast<int>(missing[b]), parity_count));
  }
  return std::equal(check.begin(), check.end(), parity[parity_rows[e]].begin(),
                    parity[parity_rows[e]].end());
}

}  // namespace multipath
}  // namespace webrtc
