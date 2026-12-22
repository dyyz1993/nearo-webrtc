/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <random>
#include <vector>

#include "modules/multipath/erasure_coder.h"
#include "modules/multipath/multipath_protocol.h"
#include "modules/multipath/path_reassembler.h"
#include "modules/multipath/path_scheduler.h"
#include "modules/multipath/path_selector.h"
#include "modules/multipath/path_stability.h"
#include "modules/multipath/quality_policy.h"
#include "modules/multipath/simulated_pipeline.h"
#include "rtc_base/byte_order.h"
#include "test/gtest.h"

namespace webrtc {
namespace multipath {
namespace {

PathMetrics MakePath(const std::string& id,
                     int rtt_ms,
                     double loss_ratio,
                     int bandwidth_kbps,
                     int jitter_ms = 5) {
  PathMetrics path;
  path.id = id;
  path.rtt_ms = rtt_ms;
  path.loss_ratio = loss_ratio;
  path.bandwidth_kbps = bandwidth_kbps;
  path.jitter_ms = jitter_ms;
  path.feedback_alive = true;
  return path;
}

TEST(PathSelectorTest, RejectsBandwidthOutsideSimulationBand) {
  std::vector<PathMetrics> candidates = {
      MakePath("slow", 50, 0.01, 1500),
      MakePath("ok", 52, 0.01, 4000),
      MakePath("fast-cap", 54, 0.01, 12000),
  };
  SelectionResult result = SelectPaths(candidates, 10);
  ASSERT_EQ(result.selected.size(), 1u);
  EXPECT_EQ(result.selected[0].metrics.id, "ok");
  EXPECT_EQ(result.rejected.size(), 2u);
}

TEST(PathSelectorTest, PrefersClosestRttWindowThenLowerLoss) {
  std::vector<PathMetrics> candidates;
  for (int i = 0; i < 10; ++i) {
    candidates.push_back(
        MakePath("near-" + std::to_string(i), 50 + i, 0.05, 5000));
  }
  for (int i = 0; i < 10; ++i) {
    candidates.push_back(
        MakePath("far-" + std::to_string(i), 180 + i, 0.00, 9000));
  }
  SelectionResult result = SelectPaths(candidates, 10);
  ASSERT_EQ(result.selected.size(), 10u);
  EXPECT_LE(result.rtt_span_ms, 9);
  for (const PathDecision& decision : result.selected) {
    EXPECT_EQ(decision.metrics.id.rfind("near-", 0), 0u);
  }
}

TEST(PathSelectorTest, WithinSameRttWindowPrefersLowerLoss) {
  std::vector<PathMetrics> candidates = {
      MakePath("a", 60, 0.20, 4000), MakePath("b", 61, 0.01, 4000),
      MakePath("c", 62, 0.10, 4000), MakePath("d", 63, 0.02, 4000),
  };
  SelectionResult result = SelectPaths(candidates, 2);
  ASSERT_EQ(result.selected.size(), 2u);
  // a and b are the closest low-RTT pair. Loss ranks them after selection.
  EXPECT_EQ(result.selected[0].metrics.id, "b");
  EXPECT_EQ(result.selected[1].metrics.id, "a");
}

TEST(PathStabilityTest, KeepsUniformTwentyPercentLoss) {
  std::vector<PathMetrics> active = {
      MakePath("a", 55, 0.20, 4000),
      MakePath("b", 58, 0.20, 5000),
      MakePath("c", 60, 0.19, 6000),
  };
  StabilityResult result = EvictUnstablePaths(active);
  EXPECT_EQ(result.kept.size(), 3u);
  EXPECT_TRUE(result.evicted.empty());
}

TEST(PathStabilityTest, EvictsDivergedAndDeadPaths) {
  std::vector<PathMetrics> active = {
      MakePath("stable", 55, 0.05, 4000),
      MakePath("jitter", 56, 0.05, 4000, 90),
      MakePath("dead", 57, 0.05, 4000),
  };
  active[2].feedback_alive = false;
  StabilityResult result = EvictUnstablePaths(active);
  ASSERT_EQ(result.kept.size(), 1u);
  EXPECT_EQ(result.kept[0].metrics.id, "stable");
  EXPECT_EQ(result.evicted.size(), 2u);
}

TEST(QualityPolicyTest, Caps4kPeakAt40Mbps) {
  std::vector<PathMetrics> paths;
  for (int i = 0; i < 10; ++i) {
    paths.push_back(MakePath("p" + std::to_string(i), 50, 0.01, 10000));
  }
  QualityTarget target = ChooseQuality(paths);
  EXPECT_EQ(target.resolution, VideoResolution::k4k);
  EXPECT_LE(target.bitrate_kbps, kMax4kPeakBitrateKbps);
}

TEST(QualityPolicyTest, SharedBottleneckPreventsNaiveSum) {
  std::vector<PathMetrics> paths = {
      MakePath("a", 50, 0.01, 8000),
      MakePath("b", 52, 0.01, 8000),
  };
  QualityTarget summed = ChooseQuality(paths);
  QualityTarget capped = ChooseQuality(paths, 8000);
  EXPECT_GT(summed.usable_bandwidth_kbps, capped.usable_bandwidth_kbps);
  EXPECT_EQ(capped.usable_bandwidth_kbps, 8000);
  EXPECT_EQ(capped.resolution, VideoResolution::k1080p);
}

TEST(QualityPolicyTest, MovesFrom720pThrough1080pToward4k) {
  std::vector<PathMetrics> lowest = {MakePath("a", 50, 0.01, 4000)};
  std::vector<PathMetrics> low = {MakePath("a", 50, 0.01, 6000)};
  std::vector<PathMetrics> high;
  for (int i = 0; i < 6; ++i) {
    high.push_back(MakePath("p" + std::to_string(i), 50, 0.01, 8000));
  }
  // Under the 1080p threshold the 720p floor step takes over.
  EXPECT_EQ(ChooseQuality(lowest).resolution, VideoResolution::k720p);
  EXPECT_EQ(ChooseQuality(low).resolution, VideoResolution::k1080p);
  EXPECT_EQ(ChooseQuality(high).resolution, VideoResolution::k4k);
}

// ---------------------------------------------------------------------------
// Erasure code
// ---------------------------------------------------------------------------

std::vector<std::vector<uint8_t>> RandomSymbols(size_t count,
                                                size_t length,
                                                std::mt19937& rng) {
  std::vector<std::vector<uint8_t>> symbols(count, std::vector<uint8_t>(length));
  for (auto& symbol : symbols) {
    for (uint8_t& byte : symbol) {
      byte = rng();
    }
  }
  return symbols;
}

TEST(ReedSolomonCoderTest, ParityCountGrowsWithLossAndStaysInBounds) {
  EXPECT_EQ(ReedSolomonCoder::ParityCount(100, 0.0, 1e-4), 0);
  const int low = ReedSolomonCoder::ParityCount(100, 0.02, 1e-4);
  const int high = ReedSolomonCoder::ParityCount(100, 0.20, 1e-4);
  const int strict = ReedSolomonCoder::ParityCount(100, 0.20, 1e-6);
  EXPECT_GT(low, 0);
  EXPECT_GT(high, low);
  EXPECT_GT(strict, high);
  EXPECT_LE(high, 255 - 100);
  // A one packet frame fails only when the media packet and every parity
  // packet are lost: 0.2^(1 + m) <= 1e-4 needs m = 5.
  EXPECT_EQ(ReedSolomonCoder::ParityCount(1, 0.20, 1e-4), 5);
  EXPECT_EQ(ReedSolomonCoder::ParityCount(1, 0.20, 1e-6), 8);
  // At 20% loss parity is just under half of the media for a large frame.
  EXPECT_GE(high, 45);
  EXPECT_LE(high, 55);
}

TEST(ReedSolomonCoderTest, RepairsAnyLossPatternUpToParityCount) {
  std::mt19937 rng(1234);
  for (int k : {1, 2, 7, 20, 100, 170}) {
    const int m = ReedSolomonCoder::ParityCount(k, 0.20, 1e-4);
    const size_t length = 40 + rng() % 300;
    const std::vector<std::vector<uint8_t>> original =
        RandomSymbols(k, length, rng);
    std::vector<ReedSolomonCoder::Symbol> media;
    for (const auto& symbol : original) {
      media.emplace_back(symbol);
    }
    const std::vector<std::vector<uint8_t>> parity =
        ReedSolomonCoder::Encode(media, m);
    ASSERT_EQ(parity.size(), static_cast<size_t>(m));
    for (size_t i = 0; i < parity.size(); ++i) {
      ASSERT_EQ(parity[i].size(), length);
    }
    // Exactly m losses, the worst case, in a few random placements.
    for (int trial = 0; trial < 6; ++trial) {
      std::vector<int> indexes(k + m);
      for (int i = 0; i < k + m; ++i) {
        indexes[i] = i;
      }
      std::shuffle(indexes.begin(), indexes.end(), rng);
      std::vector<bool> lost(k + m, false);
      for (int i = 0; i < m; ++i) {
        lost[indexes[i]] = true;
      }
      std::vector<ReedSolomonCoder::Symbol> known_media(
          media.begin(), media.end());
      std::vector<ReedSolomonCoder::Symbol> known_parity;
      for (const auto& symbol : parity) {
        known_parity.emplace_back(symbol);
      }
      for (int i = 0; i < k; ++i) {
        if (lost[i]) {
          known_media[i] = ReedSolomonCoder::Symbol();
        }
      }
      for (int j = 0; j < m; ++j) {
        if (lost[k + j]) {
          known_parity[j] = ReedSolomonCoder::Symbol();
        }
      }
      std::vector<std::vector<uint8_t>> restored_storage(
          k, std::vector<uint8_t>(length));
      std::vector<ReedSolomonCoder::MutableSymbol> restored;
      for (auto& symbol : restored_storage) {
        restored.emplace_back(symbol);
      }
      // Nothing to do without a media loss; otherwise the parity that is
      // still there has to outnumber the losses.
      const size_t lost_media =
          std::count(lost.begin(), lost.begin() + k, true);
      const size_t lost_parity =
          std::count(lost.begin() + k, lost.end(), true);
      const bool recoverable =
          lost_media == 0 || m - lost_parity >= lost_media;
      EXPECT_EQ(ReedSolomonCoder::Decode(known_media, known_parity, restored),
                recoverable)
          << "k=" << k << " m=" << m;
      for (int i = 0; i < k; ++i) {
        if (lost[i]) {
          EXPECT_EQ(restored_storage[i], original[i]) << "k=" << k << " i=" << i;
        }
      }
    }
  }
}

TEST(ReedSolomonCoderTest, RejectsMoreLossesThanParity) {
  std::mt19937 rng(99);
  const int k = 10;
  const int m = ReedSolomonCoder::ParityCount(k, 0.20, 1e-4);
  const std::vector<std::vector<uint8_t>> original =
      RandomSymbols(k, 200, rng);
  std::vector<ReedSolomonCoder::Symbol> media;
  for (const auto& symbol : original) {
    media.emplace_back(symbol);
  }
  std::vector<ReedSolomonCoder::Symbol> parity;
  for (const auto& symbol : ReedSolomonCoder::Encode(media, m)) {
    parity.emplace_back(symbol);
  }
  // Lose one more media packet than there is parity.
  const int keep_parity = 3;
  for (int j = keep_parity; j < m; ++j) {
    parity[j] = ReedSolomonCoder::Symbol();
  }
  for (int i = 0; i <= keep_parity; ++i) {
    media[i] = ReedSolomonCoder::Symbol();
  }
  std::vector<std::vector<uint8_t>> restored_storage(
      k, std::vector<uint8_t>(200));
  std::vector<ReedSolomonCoder::MutableSymbol> restored;
  for (auto& symbol : restored_storage) {
    restored.emplace_back(symbol);
  }
  EXPECT_FALSE(ReedSolomonCoder::Decode(media, parity, restored));
}

TEST(ReedSolomonCoderTest, DetectsCorruptedRepair) {
  std::mt19937 rng(7);
  const int k = 30;
  const int m = 20;
  const std::vector<std::vector<uint8_t>> original =
      RandomSymbols(k, 1200, rng);
  std::vector<ReedSolomonCoder::Symbol> media;
  for (const auto& symbol : original) {
    media.emplace_back(symbol);
  }
  std::vector<std::vector<uint8_t>> parity_data =
      ReedSolomonCoder::Encode(media, m);
  // Corrupt the first parity packet, which is the row the repair uses. The
  // check against an unused parity row has to notice the wrong repair.
  parity_data[0][5] ^= 0xFF;
  std::vector<ReedSolomonCoder::Symbol> parity;
  for (const auto& symbol : parity_data) {
    parity.emplace_back(symbol);
  }
  media[4] = ReedSolomonCoder::Symbol();
  std::vector<std::vector<uint8_t>> restored_storage(
      k, std::vector<uint8_t>(1200));
  std::vector<ReedSolomonCoder::MutableSymbol> restored;
  for (auto& symbol : restored_storage) {
    restored.emplace_back(symbol);
  }
  EXPECT_FALSE(ReedSolomonCoder::Decode(media, parity, restored));
}

// ---------------------------------------------------------------------------
// Wire protocol
// ---------------------------------------------------------------------------

TEST(MultipathProtocolTest, FrameHeaderRoundTrip) {
  const uint8_t payload[3] = {1, 2, 3};
  PathFrameHeader header;
  header.type = PathFrameType::kParity;
  header.path_seq = 40000;
  header.session_id = 0xDEADBEEF;
  Buffer frame;
  WritePathFrameHeader(header, payload, &frame);
  ASSERT_EQ(frame.size(), kPathFrameHeaderSize + 3);
  EXPECT_EQ(frame[0], kPathFrameMagic);
  PathFrameHeader parsed;
  std::span<const uint8_t> parsed_payload;
  ASSERT_TRUE(ParsePathFrameHeader(frame, &parsed, &parsed_payload));
  EXPECT_EQ(parsed.type, PathFrameType::kParity);
  EXPECT_EQ(parsed.path_seq, 40000);
  EXPECT_EQ(parsed.session_id, 0xDEADBEEFu);
  EXPECT_EQ(parsed.payload_length, 3u);
  ASSERT_EQ(parsed_payload.size(), 3u);
  EXPECT_EQ(parsed_payload[2], 3);
  // Not a multipath frame: an RTP packet (version 2) and a truncated frame.
  uint8_t rtp[12] = {};
  rtp[0] = 0x80;
  EXPECT_FALSE(ParsePathFrameHeader(rtp, &parsed, &parsed_payload));
  EXPECT_FALSE(ParsePathFrameHeader(std::span(frame).first(4), &parsed,
                                    &parsed_payload));
  // Length field has to match.
  frame[5] = 9;
  EXPECT_FALSE(ParsePathFrameHeader(frame, &parsed, &parsed_payload));
}

TEST(MultipathProtocolTest, MessageRoundTrips) {
  Buffer out;
  HandshakeMessage handshake{1234567890, 2, 4};
  WriteHandshake(handshake, &out);
  HandshakeMessage parsed_handshake;
  ASSERT_TRUE(ParseHandshake(out, &parsed_handshake));
  EXPECT_EQ(parsed_handshake.session_epoch_us, 1234567890u);
  EXPECT_EQ(parsed_handshake.step, 2);
  EXPECT_EQ(parsed_handshake.total_steps, 4);
  EXPECT_FALSE(ParseHandshake(out, &parsed_handshake) && false);

  WritePing({77, 1000}, &out);
  PingMessage ping;
  ASSERT_TRUE(ParsePing(out, &ping));
  EXPECT_EQ(ping.seq, 77u);
  EXPECT_EQ(ping.send_time_us, 1000);

  WritePingEcho({77, 1000, 1030}, &out);
  PingEchoMessage echo;
  ASSERT_TRUE(ParsePingEcho(out, &echo));
  EXPECT_EQ(echo.seq, 77u);
  EXPECT_EQ(echo.send_time_us, 1000);
  EXPECT_EQ(echo.recv_time_us, 1030);

  PathReportMessage report{100, 250, 240, 300000, 40000, 5000};
  WriteReport(report, &out);
  PathReportMessage parsed_report;
  ASSERT_TRUE(ParseReport(out, &parsed_report));
  EXPECT_EQ(parsed_report.first_seq, 100u);
  EXPECT_EQ(parsed_report.expected, 250u);
  EXPECT_EQ(parsed_report.received, 240u);
  EXPECT_EQ(parsed_report.received_bytes, 300000u);
  EXPECT_EQ(parsed_report.probe_bytes, 40000u);
  EXPECT_EQ(parsed_report.report_time_us, 5000);
  // received must never exceed expected.
  report.received = 251;
  WriteReport(report, &out);
  EXPECT_FALSE(ParseReport(out, &parsed_report));

  ParityMessage parity;
  parity.ssrc = 42;
  parity.rtp_timestamp = 90000;
  parity.first_seq = 17;
  parity.media_count = 10;
  parity.parity_count = 12;
  parity.parity_index = 3;
  parity.symbol_length = 5;
  parity.last_packet_length = 2;
  parity.last_group_of_frame = true;
  out.Clear();
  WriteParityHeader(parity, &out);
  ASSERT_EQ(out.size(), kParityHeaderSize);
  const uint8_t symbol[5] = {9, 8, 7, 6, 5};
  out.AppendData(symbol, 5);
  ParityMessage parsed_parity;
  std::span<const uint8_t> parsed_symbol;
  ASSERT_TRUE(ParseParityHeader(out, &parsed_parity, &parsed_symbol));
  EXPECT_EQ(parsed_parity.ssrc, 42u);
  EXPECT_EQ(parsed_parity.first_seq, 17);
  EXPECT_EQ(parsed_parity.media_count, 10);
  EXPECT_EQ(parsed_parity.parity_count, 12);
  EXPECT_EQ(parsed_parity.parity_index, 3);
  EXPECT_EQ(parsed_parity.symbol_length, 5);
  EXPECT_EQ(parsed_parity.last_packet_length, 2);
  EXPECT_TRUE(parsed_parity.last_group_of_frame);
  ASSERT_EQ(parsed_symbol.size(), 5u);
  EXPECT_EQ(parsed_symbol[0], 9);

  WriteInput(5, 4321, symbol, &out);
  InputMessage input;
  std::span<const uint8_t> body;
  ASSERT_TRUE(ParseInput(out, &input, &body));
  EXPECT_EQ(input.seq, 5u);
  EXPECT_EQ(input.send_time_us, 4321);
  ASSERT_EQ(body.size(), 5u);
  WriteInputAck(5, &out);
  uint32_t ack = 0;
  ASSERT_TRUE(ParseInputAck(out, &ack));
  EXPECT_EQ(ack, 5u);
}

// ---------------------------------------------------------------------------
// Scheduler + reassembler over a fake path network
// ---------------------------------------------------------------------------

constexpr int kTestMediaPayloadType = 96;
constexpr int kTestRtxPayloadType = 97;
constexpr uint32_t kTestSsrc = 0x1234;

Buffer MakeRtpPacket(uint16_t sequence,
                     uint32_t timestamp,
                     bool marker,
                     size_t payload_bytes,
                     int payload_type = kTestMediaPayloadType) {
  Buffer packet = Buffer::CreateUninitializedWithSize(12 + payload_bytes);
  packet[0] = 0x80;  // V=2, no padding, no CSRC.
  packet[1] = (marker ? 0x80 : 0) | payload_type;
  SetBE16(std::span(packet).subspan(2, 2), sequence);
  SetBE32(std::span(packet).subspan(4, 4), timestamp);
  SetBE32(std::span(packet).subspan(8, 4), kTestSsrc);
  for (size_t i = 12; i < packet.size(); ++i) {
    packet[i] = static_cast<uint8_t>(sequence + i);
  }
  return packet;
}

struct InFlight {
  int64_t arrival_ms;
  size_t order;
  PathFrameType type;
  Buffer payload;
};

class FakePathNetwork {
 public:
  // Paths: id -> (rate_kbps, one way delay_ms).
  explicit FakePathNetwork(std::map<std::string, std::pair<int, int>> paths)
      : paths_(std::move(paths)) {}

  bool Send(const std::string& path_id,
            PathFrameType type,
            std::span<const uint8_t> payload) {
    sent_packets_[path_id]++;
    sent_bytes_[path_id] += payload.size() + kPathFrameHeaderSize;
    InFlight packet;
    packet.arrival_ms =
        now_ms_ + paths_[path_id].second + rng_() % (jitter_ms_ + 1);
    packet.order = order_++;
    packet.type = type;
    packet.payload = Buffer(payload.data(), payload.size());
    in_flight_.push_back(std::move(packet));
    return true;
  }

  // Moves time to `now` and hands everything that arrived to `deliver`.
  template <typename Deliver>
  void AdvanceTo(int64_t now, Deliver deliver) {
    now_ms_ = now;
    std::stable_sort(in_flight_.begin(), in_flight_.end(),
                     [](const InFlight& a, const InFlight& b) {
                       return a.arrival_ms < b.arrival_ms;
                     });
    size_t kept = 0;
    for (size_t i = 0; i < in_flight_.size(); ++i) {
      if (in_flight_[i].arrival_ms > now) {
        if (kept != i) {
          in_flight_[kept] = std::move(in_flight_[i]);
        }
        ++kept;
        continue;
      }
      if (std::uniform_real_distribution<>(0.0, 1.0)(rng_) < loss_ratio_) {
        lost_packets_++;
        continue;
      }
      deliver(in_flight_[i].type, in_flight_[i].payload,
              Timestamp::Millis(in_flight_[i].arrival_ms));
    }
    in_flight_.resize(kept);
  }

  void set_loss(double loss_ratio) { loss_ratio_ = loss_ratio; }
  void set_jitter(int jitter_ms) { jitter_ms_ = jitter_ms; }
  int64_t now_ms() const { return now_ms_; }
  uint64_t lost_packets() const { return lost_packets_; }
  uint64_t sent_packets(const std::string& path) const {
    return Count(sent_packets_, path);
  }
  uint64_t sent_bytes(const std::string& path) const {
    return Count(sent_bytes_, path);
  }

 private:
  static uint64_t Count(const std::map<std::string, uint64_t>& counts,
                        const std::string& path) {
    const auto it = counts.find(path);
    return it == counts.end() ? 0 : it->second;
  }

  std::map<std::string, std::pair<int, int>> paths_;
  std::mt19937 rng_{42};
  std::vector<InFlight> in_flight_;
  int64_t now_ms_ = 0;
  size_t order_ = 0;
  double loss_ratio_ = 0.0;
  int jitter_ms_ = 0;
  uint64_t lost_packets_ = 0;
  std::map<std::string, uint64_t> sent_packets_;
  std::map<std::string, uint64_t> sent_bytes_;
};

class TransportPair {
 public:
  TransportPair(PathScheduler::Config config,
                std::map<std::string, std::pair<int, int>> paths)
      : network_(std::move(paths)),
        scheduler_(config,
                   {.send = [this](const std::string& path_id,
                                  PathFrameType type,
                                  std::span<const uint8_t> payload) {
                     return network_.Send(path_id, type, payload);
                   },
                    .on_rtp_sent = [this](const PacketOptions&, size_t) {
                      ++rtp_sent_;
                    }}),
        reassembler_(ReassemblerConfig{},
                     [this](std::span<const uint8_t> rtp, Timestamp, bool) {
                       delivered_.emplace_back(rtp.data(), rtp.size());
                     }) {}

  PathScheduler& scheduler() { return scheduler_; }
  PathReassembler& reassembler() { return reassembler_; }
  FakePathNetwork& network() { return network_; }
  uint64_t rtp_sent() const { return rtp_sent_; }
  const std::vector<Buffer>& delivered() const { return delivered_; }

  // Runs the clock until `until_ms`, pumping scheduler and reassembler.
  void RunUntil(int64_t until_ms) {
    for (;;) {
      const Timestamp now = Timestamp::Millis(now_ms_);
      Timestamp next = scheduler_.Pump(now);
      const Timestamp reassemble_at = reassembler_.Pump(now);
      if (reassemble_at.IsFinite()) {
        next = next.IsFinite() ? std::min(next, reassemble_at) : reassemble_at;
      }
      // Step on whole milliseconds so every step refills a full
      // millisecond of path credit.
      int64_t next_ms =
          next.IsFinite() ? (next.us() + 999) / 1000 : until_ms;
      if (next_ms > until_ms) {
        next_ms = until_ms;
      }
      network_.AdvanceTo(next_ms, [&](PathFrameType type,
                                      std::span<const uint8_t> payload,
                                      Timestamp arrival) {
        OnArrived(type, payload, arrival);
      });
      now_ms_ = next_ms;
      if (now_ms_ >= until_ms) {
        break;
      }
    }
  }

  int64_t now_ms() const { return now_ms_; }

 private:
  void OnArrived(PathFrameType type,
                 std::span<const uint8_t> payload,
                 Timestamp arrival) {
    now_ms_ = std::max(now_ms_, arrival.ms());
    switch (type) {
      case PathFrameType::kRtp:
        if (!payload.empty() && (payload[1] & 0x7F) == kTestMediaPayloadType) {
          reassembler_.OnMediaPacket(payload, arrival);
        } else {
          reassembler_.OnOtherRtp(payload, arrival);
        }
        break;
      case PathFrameType::kParity:
        reassembler_.OnParity(payload, arrival);
        break;
      default:
        break;
    }
  }

  FakePathNetwork network_;
  PathScheduler scheduler_;
  PathReassembler reassembler_;
  std::vector<Buffer> delivered_;
  int64_t now_ms_ = 0;
  uint64_t rtp_sent_ = 0;
};

PathScheduler::Config MakeSchedulerConfig() {
  PathScheduler::Config config;
  config.media_payload_type = kTestMediaPayloadType;
  config.rtx_payload_type = kTestRtxPayloadType;
  config.media_ssrc = kTestSsrc;
  return config;
}

// Reads the sequence numbers of the delivered media packets.
std::vector<uint16_t> DeliveredSequences(const TransportPair& pair) {
  std::vector<uint16_t> sequences;
  for (const Buffer& packet : pair.delivered()) {
    if (packet.size() >= 12 && (packet[1] & 0x7F) == kTestMediaPayloadType) {
      sequences.push_back(GetBE16(std::span(packet).subspan(2, 2)));
    }
  }
  return sequences;
}

TEST(PathTransportTest, StripesMediaOverEveryPathProportionallyToRate) {
  // Ten paths in the 2-10 Mbps band, as the acceptance rules ask for.
  std::map<std::string, std::pair<int, int>> paths;
  std::vector<SchedulerPath> scheduler_paths;
  for (int i = 0; i < 10; ++i) {
    const std::string id = "path-" + std::to_string(i);
    const int rate = 2000 + i * 800;  // 2000 .. 9200 kbps
    paths[id] = {rate, 25 + i};
    SchedulerPath path;
    path.id = id;
    path.rate_kbps = rate;
    scheduler_paths.push_back(path);
  }
  PathScheduler::Config config = MakeSchedulerConfig();
  // The saturating burst below offers 20 frames at one instant; without a
  // real capture clock they would all count as equally old.
  config.frame_max_age_ms = 10000;
  TransportPair pair(config, paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);

  uint16_t sequence = 0;
  // Ten frames of 60 packets each, 30 fps.
  for (int frame = 0; frame < 10; ++frame) {
    for (int packet = 0; packet < 60; ++packet) {
      const bool marker = packet == 59;
      pair.scheduler().EnqueueRtp(MakeRtpPacket(sequence, frame * 3000, marker,
                                                marker ? 500 : 1200),
                                  PacketOptions(),
                                  Timestamp::Millis(pair.now_ms()));
      ++sequence;
    }
    pair.RunUntil(pair.now_ms() + 33);
  }
  pair.RunUntil(pair.now_ms() + 200);

  // Every media packet was delivered, in order and exactly once.
  const std::vector<uint16_t> sequences = DeliveredSequences(pair);
  ASSERT_EQ(sequences.size(), 600u);
  for (size_t i = 0; i < sequences.size(); ++i) {
    EXPECT_EQ(sequences[i], i) << "i=" << i;
  }
  EXPECT_EQ(pair.reassembler().stats().frames_released, 10u);
  EXPECT_EQ(pair.reassembler().stats().frames_complete, 10u);
  EXPECT_EQ(pair.reassembler().stats().frames_incomplete, 0u);

  // Per path pacing respected the configured rate.
  const int64_t session_ms = pair.now_ms();
  for (int i = 0; i < 10; ++i) {
    const std::string id = "path-" + std::to_string(i);
    const int64_t kbps = pair.network().sent_bytes(id) * 8 / session_ms;
    EXPECT_LE(kbps, 2000 + i * 800 + 1) << id;
  }
  EXPECT_EQ(pair.rtp_sent(), 600u);

  // Saturating load: 1.2 MB offered at once, more than the bundle can carry
  // in 100 ms. Now every path is the binding constraint and the media is
  // really striped over all ten paths, each taking its rate share.
  std::map<std::string, uint64_t> before;
  for (int i = 0; i < 10; ++i) {
    before["path-" + std::to_string(i)] =
        pair.network().sent_packets("path-" + std::to_string(i));
  }
  for (int frame = 10; frame < 30; ++frame) {
    for (int packet = 0; packet < 50; ++packet) {
      const bool marker = packet == 49;
      pair.scheduler().EnqueueRtp(MakeRtpPacket(sequence, frame * 3000, marker,
                                                marker ? 1000 : 1200),
                                  PacketOptions(),
                                  Timestamp::Millis(pair.now_ms()));
      ++sequence;
    }
  }
  pair.RunUntil(pair.now_ms() + 600);
  ASSERT_EQ(DeliveredSequences(pair).size(), 1600u);
  EXPECT_EQ(pair.reassembler().stats().frames_complete, 30u);

  std::map<std::string, uint64_t> burst;
  uint64_t burst_total = 0;
  for (int i = 0; i < 10; ++i) {
    const std::string id = "path-" + std::to_string(i);
    burst[id] = pair.network().sent_packets(id) - before[id];
    burst_total += burst[id];
  }
  for (int i = 0; i < 10; ++i) {
    const std::string id = "path-" + std::to_string(i);
    const double expected_share = (2000 + i * 800) / 56000.0;
    EXPECT_NEAR(burst[id] / static_cast<double>(burst_total), expected_share,
                expected_share * 0.12)
        << id << " got " << burst[id] << " of " << burst_total;
  }
  EXPECT_GT(burst["path-9"], burst["path-0"] * 3);
  EXPECT_LT(burst["path-9"], burst["path-0"] * 6);
}

TEST(PathTransportTest, RepairsTwentyPercentLossWithoutRetransmission) {
  std::map<std::string, std::pair<int, int>> paths;
  std::vector<SchedulerPath> scheduler_paths;
  for (int i = 0; i < 10; ++i) {
    const std::string id = "path-" + std::to_string(i);
    paths[id] = {2000 + i * 800, 25 + i};
    SchedulerPath path;
    path.id = id;
    path.rate_kbps = 2000 + i * 800;
    scheduler_paths.push_back(path);
  }
  TransportPair pair(MakeSchedulerConfig(), paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.25);
  pair.network().set_loss(0.20);
  pair.network().set_jitter(2);

  uint16_t sequence = 0;
  const int kFrames = 120;
  const int kPacketsPerFrame = 40;  // About 50 kB per frame.
  for (int frame = 0; frame < kFrames; ++frame) {
    for (int packet = 0; packet < kPacketsPerFrame; ++packet) {
      const bool marker = packet == kPacketsPerFrame - 1;
      pair.scheduler().EnqueueRtp(
          MakeRtpPacket(sequence, frame * 3000, marker, marker ? 700 : 1200),
          PacketOptions(), Timestamp::Millis(pair.now_ms()));
      ++sequence;
    }
    pair.RunUntil(pair.now_ms() + 33);
  }
  pair.RunUntil(pair.now_ms() + 200);

  const ReassemblerStats stats = pair.reassembler().stats();
  // The network really dropped one packet in five.
  const uint64_t sent = pair.network().sent_packets("path-0") +
                        pair.network().sent_packets("path-1") +
                        pair.network().sent_packets("path-2") +
                        pair.network().sent_packets("path-3") +
                        pair.network().sent_packets("path-4") +
                        pair.network().sent_packets("path-5") +
                        pair.network().sent_packets("path-6") +
                        pair.network().sent_packets("path-7") +
                        pair.network().sent_packets("path-8") +
                        pair.network().sent_packets("path-9");
  EXPECT_NEAR(static_cast<double>(pair.network().lost_packets()) / sent, 0.20,
              0.02);
  ASSERT_EQ(stats.frames_released, static_cast<uint64_t>(kFrames));
  // Every frame arrived complete although about 960 packets were lost: the
  // erasure code repaired them without waiting for a retransmission.
  EXPECT_EQ(stats.frames_complete, static_cast<uint64_t>(kFrames));
  EXPECT_EQ(stats.frames_incomplete, 0u);
  EXPECT_GT(stats.packets_recovered, 700u);
  EXPECT_GT(stats.frames_repaired, static_cast<uint64_t>(kFrames) / 2);
  EXPECT_EQ(stats.group_decode_failures, 0u);
  const std::vector<uint16_t> sequences = DeliveredSequences(pair);
  ASSERT_EQ(sequences.size(), static_cast<size_t>(kFrames * kPacketsPerFrame));
  for (size_t i = 0; i < sequences.size(); ++i) {
    EXPECT_EQ(sequences[i], i) << "i=" << i;
  }
}

TEST(PathTransportTest, ControlTrafficBypassesAFullMediaQueueAndIsRedundant) {
  std::map<std::string, std::pair<int, int>> paths = {
      {"a", {2000, 40}}, {"b", {2000, 30}}, {"c", {2000, 20}}};
  std::vector<SchedulerPath> scheduler_paths;
  for (const auto& [id, rate_delay] : paths) {
    SchedulerPath path;
    path.id = id;
    path.rate_kbps = rate_delay.first;
    path.rtt_ms = rate_delay.second * 2;
    scheduler_paths.push_back(path);
  }
  TransportPair pair(MakeSchedulerConfig(), paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);

  // 400 kB of video, more than half a second of queue at 6 Mbps.
  uint16_t sequence = 0;
  const int64_t start = pair.now_ms();
  for (int packet = 0; packet < 330; ++packet) {
    pair.scheduler().EnqueueRtp(
        MakeRtpPacket(sequence++, 0, packet == 329, 1200), PacketOptions(),
        Timestamp::Millis(start));
  }
  const uint8_t rtcp[40] = {};
  pair.scheduler().EnqueueRtcp(rtcp, Timestamp::Millis(start));
  // Control input goes out at once, twice, on the two lowest RTT paths.
  EXPECT_EQ(pair.scheduler().SendRedundant(PathFrameType::kInput, rtcp), 2u);

  // Before any media left the scheduler the control packets are already on
  // the wire, on "c" (RTT 40 ms) and "b" (RTT 60 ms), none on "a".
  EXPECT_EQ(pair.network().sent_packets("c"), 2u);
  EXPECT_EQ(pair.network().sent_packets("b"), 2u);
  EXPECT_EQ(pair.network().sent_packets("a"), 0u);
  EXPECT_EQ(pair.rtp_sent(), 0u);

  pair.RunUntil(start + 60);
  for (const char* id : {"a", "b", "c"}) {
    EXPECT_GT(pair.network().sent_packets(id), 2u) << id;
  }
}

TEST(PathTransportTest, DropsStaleFramesInsteadOfDelayingNewOnes) {
  std::map<std::string, std::pair<int, int>> paths = {{"a", {2000, 20}}};
  std::vector<SchedulerPath> scheduler_paths;
  SchedulerPath only;
  only.id = "a";
  only.rate_kbps = 2000;
  scheduler_paths.push_back(only);
  PathScheduler::Config config = MakeSchedulerConfig();
  config.frame_max_age_ms = 150;
  TransportPair pair(config, paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);

  // Frame 0 is huge (stalls the 2 Mbps path for ~700 ms), frames 1..6 are
  // small and queue up behind it.
  uint16_t sequence = 0;
  const int64_t start = pair.now_ms();
  for (int packet = 0; packet < 140; ++packet) {
    pair.scheduler().EnqueueRtp(
        MakeRtpPacket(sequence++, 1000, packet == 139, 1200), PacketOptions(),
        Timestamp::Millis(start));
  }
  for (int frame = 1; frame <= 6; ++frame) {
    for (int packet = 0; packet < 3; ++packet) {
      pair.scheduler().EnqueueRtp(
          MakeRtpPacket(sequence++, 1000 + frame * 3000, packet == 2, 900),
          PacketOptions(), Timestamp::Millis(start + frame * 33));
    }
  }
  // Without stale frame handling the small frames would wait behind all
  // 700 ms of frame 0. With it, frame 0 is abandoned once it is 150 ms old
  // and the frames behind it get the wire right away.
  pair.RunUntil(start + 300);

  const SchedulerStats stats = pair.scheduler().stats();
  EXPECT_EQ(stats.stale_frames_dropped, 1u);
  // 140 media packets plus parity, minus the 150 ms worth that went out.
  EXPECT_GE(stats.stale_packets_dropped, 105u);
  EXPECT_LE(stats.stale_packets_dropped, 125u);
  const std::vector<uint16_t> sequences = DeliveredSequences(pair);
  ASSERT_FALSE(sequences.empty());
  // Every frame behind the stale one arrived complete, 300 ms into the
  // session.
  for (uint16_t seq = sequence - 18; seq < sequence; ++seq) {
    EXPECT_TRUE(std::find(sequences.begin(), sequences.end(), seq) !=
                sequences.end())
        << "seq " << seq;
  }
  EXPECT_EQ(sequences.back(), sequence - 1);
}

TEST(SimulatedPipelineTest, SelectsTenFromTwentyAndEvictsUnstable) {
  PipelineSnapshot snapshot = RunSimulatedPipeline(7);
  EXPECT_EQ(snapshot.candidates.size(), 20u);
  EXPECT_EQ(snapshot.selection.selected.size(), 10u);
  EXPECT_GE(snapshot.evicted.size(), 2u);
  EXPECT_EQ(snapshot.active.size() + snapshot.evicted.size(), 10u);
  bool saw_jitter_eviction = false;
  bool saw_feedback_eviction = false;
  for (const PathDecision& decision : snapshot.evicted) {
    if (decision.reason == "jitter above limit") {
      saw_jitter_eviction = true;
    }
    if (decision.reason == "feedback lost") {
      saw_feedback_eviction = true;
    }
  }
  EXPECT_TRUE(saw_jitter_eviction);
  EXPECT_TRUE(saw_feedback_eviction);
  EXPECT_LE(snapshot.quality.bitrate_kbps, kMax4kPeakBitrateKbps);
  for (const PathDecision& decision : snapshot.selection.selected) {
    EXPECT_GE(decision.metrics.bandwidth_kbps, kMinPathBandwidthKbps);
    EXPECT_LE(decision.metrics.bandwidth_kbps, kMaxPathBandwidthKbps);
  }
}

TEST(SimulatedPipelineTest, FourKKeepsTheTransmittedPeakUnder40Mbps) {
  // The 4k policy peak bounds what leaves over any 1 s send window - media,
  // parity and retransmissions together, keyframe second included - so the
  // encoder target is fitted under it and the frames of a window are paced
  // to the target. Every throughput row of the measured failure point
  // (loss 0.2, seed 7) and of other seeds, durations and loss levels has to
  // stay under the peak, and the run gives up rate for it, not frames.
  const double losses[] = {0.0, 0.1, 0.2};
  const int64_t durations_ms[] = {5000, 15000};
  for (const uint32_t seed : {7u, 1u, 42u, 1234u}) {
    for (const double loss : losses) {
      for (const int64_t duration_ms : durations_ms) {
        SimulatedPipelineOptions options;
        options.seed = seed;
        options.loss_ratio = loss;
        options.fixed_resolution = VideoResolution::k4k;
        options.duration_ms = duration_ms;
        const SimulatedPipelineResult fixed =
            RunSimulatedPipelineSession(options);
        EXPECT_EQ(fixed.connect.resolution, "4k");
        // The fit prices the parity and retransmission room into the
        // encoder target before the session starts.
        EXPECT_LT(fixed.connect.bitrate_kbps, kMax4kPeakBitrateKbps);
        for (const ThroughputSample& sample : fixed.throughput) {
          EXPECT_LE(sample.media_kbps, kMax4kPeakBitrateKbps);
          EXPECT_LE(sample.wire_kbps, kMax4kPeakBitrateKbps);
        }
        EXPECT_LE(fixed.peak_media_kbps, kMax4kPeakBitrateKbps);
        EXPECT_LE(fixed.peak_wire_kbps, kMax4kPeakBitrateKbps);
        EXPECT_GE(fixed.avg_display_fps, 27.0);
      }
    }
  }
}

TEST(SimulatedPipelineTest, AutoModeIsBoundedByTheTransmittedPeakToo) {
  SimulatedPipelineOptions options;
  options.loss_ratio = 0.2;
  options.duration_ms = 15000;
  const SimulatedPipelineResult automatic = RunSimulatedPipelineSession(options);
  EXPECT_EQ(automatic.connect.resolution, "4k");
  EXPECT_LT(automatic.connect.bitrate_kbps, kMax4kPeakBitrateKbps);
  for (const ThroughputSample& sample : automatic.throughput) {
    EXPECT_LE(sample.wire_kbps, kMax4kPeakBitrateKbps);
    EXPECT_LE(sample.media_kbps, kMax4kPeakBitrateKbps);
  }
  EXPECT_LE(automatic.peak_wire_kbps, kMax4kPeakBitrateKbps);
  EXPECT_GE(automatic.avg_display_fps, 27.0);
}

TEST(SimulatedPipelineTest, LowerStepsKeepTheirEncoderCaps) {
  // 1080p and 1440p caps are encoder caps, not transmitted ones: their
  // keyframe seconds still run a little over the cap and the 4k fit and
  // pacing leave those steps alone.
  SimulatedPipelineOptions options;
  options.loss_ratio = 0.2;
  options.duration_ms = 5000;
  options.fixed_resolution = VideoResolution::k1080p;
  const SimulatedPipelineResult hd = RunSimulatedPipelineSession(options);
  EXPECT_EQ(hd.connect.resolution, "1080p");
  EXPECT_GE(hd.peak_media_kbps, MaxBitrateKbpsFor(VideoResolution::k1080p));
  EXPECT_LE(hd.peak_media_kbps, 9000);
  options.fixed_resolution = VideoResolution::k1440p;
  const SimulatedPipelineResult qhd = RunSimulatedPipelineSession(options);
  EXPECT_EQ(qhd.connect.resolution, "1440p");
  EXPECT_GE(qhd.peak_media_kbps, MaxBitrateKbpsFor(VideoResolution::k1440p));
  EXPECT_LE(qhd.peak_media_kbps, 26000);
  EXPECT_GE(hd.avg_display_fps, 27.0);
  EXPECT_GE(qhd.avg_display_fps, 27.0);
}

TEST(PathSelectorTest, RejectsDeadAndOutOfRangePathsWithReasons) {
  std::vector<PathMetrics> candidates = {
      MakePath("dead", 50, 0.01, 5000),
      MakePath("slow", 50, 0.01, 1999),
      MakePath("hogs", 51, 0.01, 10001),
      MakePath("ok-b", 51, 0.01, 5000),
      MakePath("ok-a", 50, 0.02, 5000),
  };
  candidates[0].feedback_alive = false;
  SelectionResult result = SelectPaths(candidates, 2);
  ASSERT_EQ(result.selected.size(), 2u);
  // Selected in loss order: "ok-b" loses less.
  EXPECT_EQ(result.selected[0].metrics.id, "ok-b");
  EXPECT_EQ(result.selected[1].metrics.id, "ok-a");
  ASSERT_EQ(result.rejected.size(), 3u);
  EXPECT_EQ(result.rejected[0].metrics.id, "dead");
  EXPECT_EQ(result.rejected[0].reason, "no feedback");
  EXPECT_EQ(result.rejected[1].reason, "bandwidth outside 2-10 Mbps");
  EXPECT_EQ(result.rejected[2].reason, "bandwidth outside 2-10 Mbps");

  // A tighter limit leaves the eligible leftover with its own reason.
  SelectionResult single = SelectPaths(candidates, 1);
  ASSERT_EQ(single.selected.size(), 1u);
  EXPECT_EQ(single.selected[0].metrics.id, "ok-a");
  ASSERT_EQ(single.rejected.size(), 4u);
  EXPECT_EQ(single.rejected.back().metrics.id, "ok-b");
  EXPECT_EQ(single.rejected.back().reason, "outside closest RTT window");

  // Nothing to choose from: nothing selected, nothing rejected.
  EXPECT_TRUE(SelectPaths({}, 5).selected.empty());
  EXPECT_TRUE(SelectPaths({}, 5).rejected.empty());
}

TEST(PathSelectorTest, PreferredPathAnchorsTheWindow) {
  std::vector<PathMetrics> candidates = {
      MakePath("a", 10, 0.0, 5000), MakePath("b", 11, 0.0, 5000),
      MakePath("c", 12, 0.0, 5000), MakePath("x", 30, 0.0, 5000),
      MakePath("d", 50, 0.0, 5000), MakePath("e", 51, 0.0, 5000),
      MakePath("f", 52, 0.0, 5000),
  };
  SelectionOptions options;
  options.limit = 3;
  options.preferred_id = "x";
  SelectionResult result = SelectPaths(candidates, options);
  ASSERT_EQ(result.selected.size(), 3u);
  // The tightest window that contains "x" spans b..x, not a..c.
  EXPECT_EQ(result.selected[0].metrics.id, "b");
  EXPECT_EQ(result.selected[1].metrics.id, "c");
  EXPECT_EQ(result.selected[2].metrics.id, "x");
  EXPECT_EQ(result.rtt_span_ms, 19);
  ASSERT_EQ(result.rejected.size(), 4u);
  EXPECT_EQ(result.rejected[0].metrics.id, "a");
  EXPECT_EQ(result.rejected[3].metrics.id, "f");

  // A preferred path that is not eligible is ignored: the globally tightest
  // window wins instead.
  options.preferred_id = "ghost";
  SelectionResult plain = SelectPaths(candidates, options);
  ASSERT_EQ(plain.selected.size(), 3u);
  EXPECT_EQ(plain.selected[0].metrics.id, "a");
  EXPECT_EQ(plain.selected[2].metrics.id, "c");
  EXPECT_EQ(plain.rtt_span_ms, 2);
}

TEST(PathSelectorTest, KeepsCurrentSetWithinStickinessMargin) {
  std::vector<PathMetrics> candidates = {
      MakePath("a", 10, 0.01, 5000), MakePath("b", 11, 0.02, 5000),
      MakePath("c", 20, 0.005, 5000), MakePath("d", 21, 0.03, 5000),
  };
  // Without a current set the tightest window wins.
  SelectionResult fresh = SelectPaths(candidates, 2);
  ASSERT_EQ(fresh.selected.size(), 2u);
  EXPECT_EQ(fresh.selected[0].metrics.id, "a");
  EXPECT_EQ(fresh.selected[1].metrics.id, "b");

  // The equally tight window that keeps the active set wins instead, so
  // measurement noise does not flap the active set.
  SelectionOptions options;
  options.limit = 2;
  options.current_ids = {"c", "d"};
  SelectionResult sticky = SelectPaths(candidates, options);
  ASSERT_EQ(sticky.selected.size(), 2u);
  EXPECT_EQ(sticky.selected[0].metrics.id, "c");
  EXPECT_EQ(sticky.selected[1].metrics.id, "d");
}

TEST(PathSelectorTest, LimitAboveCandidateCountSelectsEverything) {
  std::vector<PathMetrics> candidates = {
      MakePath("a", 60, 0.01, 4000),
      MakePath("b", 61, 0.01, 4000),
      MakePath("c", 62, 0.01, 4000),
  };
  SelectionResult result = SelectPaths(candidates, 10);
  ASSERT_EQ(result.selected.size(), 3u);
  EXPECT_EQ(result.rejected.size(), 0u);
  EXPECT_EQ(result.rtt_span_ms, 2);
  EXPECT_EQ(result.selected[0].state, PathState::kSelected);
}

TEST(PathSelectorTest, SingleSlotTakesLowestRttThenLowestLoss) {
  std::vector<PathMetrics> candidates = {
      MakePath("lossy-near", 49, 0.20, 4000),
      MakePath("mid", 50, 0.05, 4000),
      MakePath("clean", 50, 0.01, 4000),
  };
  SelectionResult result = SelectPaths(candidates, 1);
  ASSERT_EQ(result.selected.size(), 1u);
  // Delay similarity comes first, even with heavy loss.
  EXPECT_EQ(result.selected[0].metrics.id, "lossy-near");

  // Equal RTT: loss breaks the tie.
  std::vector<PathMetrics> tied = {
      MakePath("worse", 50, 0.05, 4000),
      MakePath("better", 50, 0.01, 4000),
  };
  SelectionResult tie = SelectPaths(tied, 1);
  ASSERT_EQ(tie.selected.size(), 1u);
  EXPECT_EQ(tie.selected[0].metrics.id, "better");
}

TEST(PathSelectorTest, BandwidthBandBoundaries) {
  EXPECT_FALSE(BandwidthInRange(0));
  EXPECT_FALSE(BandwidthInRange(-1));
  EXPECT_FALSE(BandwidthInRange(1999));
  EXPECT_TRUE(BandwidthInRange(2000));
  EXPECT_TRUE(BandwidthInRange(10000));
  EXPECT_FALSE(BandwidthInRange(10001));
}

TEST(PathStabilityTest, EvictsRttDivergedPath) {
  std::vector<PathMetrics> active = {
      MakePath("a", 50, 0.02, 5000), MakePath("b", 52, 0.02, 5000),
      MakePath("c", 54, 0.02, 5000), MakePath("far", 300, 0.02, 5000),
  };
  StabilityResult result = EvictUnstablePaths(active);
  ASSERT_EQ(result.kept.size(), 3u);
  ASSERT_EQ(result.evicted.size(), 1u);
  EXPECT_EQ(result.evicted[0].metrics.id, "far");
  EXPECT_EQ(result.evicted[0].reason, "rtt diverged from stable set");
  EXPECT_EQ(result.evicted[0].state, PathState::kUnstable);
}

TEST(PathStabilityTest, EvictsLossDivergedPath) {
  std::vector<PathMetrics> active = {
      MakePath("a", 50, 0.02, 5000), MakePath("b", 52, 0.02, 5000),
      MakePath("c", 54, 0.03, 5000), MakePath("spike", 55, 0.40, 5000),
  };
  StabilityResult result = EvictUnstablePaths(active);
  ASSERT_EQ(result.kept.size(), 3u);
  ASSERT_EQ(result.evicted.size(), 1u);
  EXPECT_EQ(result.evicted[0].metrics.id, "spike");
  EXPECT_EQ(result.evicted[0].reason, "loss diverged from stable set");
}

TEST(PathStabilityTest, EvictsPathThatLeftBandwidthBand) {
  std::vector<PathMetrics> active = {
      MakePath("a", 50, 0.01, 5000), MakePath("b", 52, 0.01, 4000),
      MakePath("degraded", 54, 0.01, 1500),
      MakePath("capped", 55, 0.01, 12000),
  };
  StabilityResult result = EvictUnstablePaths(active);
  ASSERT_EQ(result.kept.size(), 2u);
  ASSERT_EQ(result.evicted.size(), 2u);
  EXPECT_EQ(result.evicted[0].metrics.id, "degraded");
  EXPECT_EQ(result.evicted[0].reason, "bandwidth left 2-10 Mbps");
  EXPECT_EQ(result.evicted[1].metrics.id, "capped");
}

TEST(PathStabilityTest, LimitsAreExclusiveUpperBounds) {
  // At each limit exactly: jitter at the limit, the RTT jump at the margin
  // and the loss at median + margin are all still stable.
  std::vector<PathMetrics> at_limits = {
      MakePath("base", 50, 0.05, 5000, 5),
      MakePath("jitter-edge", 51, 0.05, 5000, 60),
      MakePath("rtt-edge", 130, 0.05, 5000, 5),
      MakePath("loss-edge", 52, 0.15, 5000, 5),
  };
  StabilityResult kept = EvictUnstablePaths(at_limits);
  EXPECT_EQ(kept.kept.size(), 4u);
  EXPECT_TRUE(kept.evicted.empty());

  // One past each limit evicts with the matching reason.
  std::vector<PathMetrics> past_limits = {
      MakePath("base", 50, 0.05, 5000, 5),
      MakePath("jitter-over", 51, 0.05, 5000, 61),
      MakePath("rtt-over", 133, 0.05, 5000, 5),
      MakePath("loss-over", 52, 0.16, 5000, 5),
  };
  StabilityResult evicted = EvictUnstablePaths(past_limits);
  ASSERT_EQ(evicted.kept.size(), 1u);
  EXPECT_EQ(evicted.kept[0].metrics.id, "base");
  ASSERT_EQ(evicted.evicted.size(), 3u);
  bool saw_jitter = false;
  bool saw_rtt = false;
  bool saw_loss = false;
  for (const PathDecision& decision : evicted.evicted) {
    if (decision.reason == "jitter above limit") {
      saw_jitter = true;
    }
    if (decision.reason == "rtt diverged from stable set") {
      saw_rtt = true;
    }
    if (decision.reason == "loss diverged from stable set") {
      saw_loss = true;
    }
  }
  EXPECT_TRUE(saw_jitter);
  EXPECT_TRUE(saw_rtt);
  EXPECT_TRUE(saw_loss);
}

TEST(QualityPolicyTest, BandwidthThresholdsMatchStepMinimums) {
  EXPECT_EQ(MinUsableKbpsFor(VideoResolution::k720p), 0);
  EXPECT_EQ(MinUsableKbpsFor(VideoResolution::k1080p), 5625);
  EXPECT_EQ(MinUsableKbpsFor(VideoResolution::k1440p), 15000);
  EXPECT_EQ(MinUsableKbpsFor(VideoResolution::k4k), 31250);
  // At the threshold the step is chosen, one kbps below it is not.
  EXPECT_EQ(ChooseQualityForBandwidth(15000).resolution,
            VideoResolution::k1440p);
  EXPECT_EQ(ChooseQualityForBandwidth(14999).resolution,
            VideoResolution::k1080p);
  EXPECT_EQ(ChooseQualityForBandwidth(5625).resolution,
            VideoResolution::k1080p);
  EXPECT_EQ(ChooseQualityForBandwidth(5624).resolution,
            VideoResolution::k720p);
  EXPECT_EQ(ChooseQualityForBandwidth(31250).resolution, VideoResolution::k4k);
  EXPECT_EQ(ChooseQualityForBandwidth(31249).resolution,
            VideoResolution::k1440p);
  // At a threshold the bitrate is the media budget (80%), not the step max.
  EXPECT_EQ(ChooseQualityForBandwidth(15000).bitrate_kbps, 12000);
  EXPECT_EQ(ChooseQualityForBandwidth(31250).bitrate_kbps, 25000);
  EXPECT_EQ(ChooseQualityForBandwidth(5625).bitrate_kbps, 4500);
  // One kbps below, 720p takes over and its own encoder cap binds.
  EXPECT_EQ(ChooseQualityForBandwidth(5624).bitrate_kbps, 3500);
}

TEST(QualityPolicyTest, OverheadIsSubtractedBeforeThresholds) {
  const QualityTarget clean = ChooseQualityForBandwidth(20000);
  EXPECT_EQ(clean.resolution, VideoResolution::k1440p);
  EXPECT_EQ(clean.bitrate_kbps, 16000);
  // 1500 overhead lowers the media budget to (20000 - 1500) * 80% = 14800:
  // the step stays 1440p and the bitrate follows the reduced budget.
  const QualityTarget loaded = ChooseQualityForBandwidth(20000, 1500);
  EXPECT_EQ(loaded.resolution, VideoResolution::k1440p);
  EXPECT_EQ(loaded.bitrate_kbps, 14800);
  // 6000 overhead pushes the budget (11200) below the 1440p threshold: the
  // step drops to 1080p and the bitrate stops at the 1080p cap.
  const QualityTarget squeezed = ChooseQualityForBandwidth(20000, 6000);
  EXPECT_EQ(squeezed.resolution, VideoResolution::k1080p);
  EXPECT_EQ(squeezed.bitrate_kbps, 8000);  // The 1080p cap, not the budget.
  // Overhead larger than the bandwidth clamps to a zero budget. The floor
  // step takes over and its bitrate follows the budget to zero.
  const QualityTarget upside_down = ChooseQualityForBandwidth(30000, 40000);
  EXPECT_EQ(upside_down.resolution, VideoResolution::k720p);
  EXPECT_EQ(upside_down.bitrate_kbps, 0);
  EXPECT_EQ(upside_down.usable_bandwidth_kbps, 30000);
  // Overhead that still leaves 28000 of budget keeps 4K.
  const QualityTarget rich = ChooseQualityForBandwidth(40000, 5000);
  EXPECT_EQ(rich.resolution, VideoResolution::k4k);
  EXPECT_EQ(rich.bitrate_kbps, 28000);
}

TEST(QualityPolicyTest, FourKCapAppliesToDirectBandwidthChoice) {
  // Far more bandwidth than any step needs: the bitrate stops at the 4K
  // peak instead of following the budget.
  const QualityTarget huge = ChooseQualityForBandwidth(100000);
  EXPECT_EQ(huge.resolution, VideoResolution::k4k);
  EXPECT_EQ(huge.usable_bandwidth_kbps, 100000);
  EXPECT_EQ(huge.bitrate_kbps, kMax4kPeakBitrateKbps);
  EXPECT_EQ(MaxBitrateKbpsFor(VideoResolution::k4k), kMax4kPeakBitrateKbps);
  // The same cap when the budget is summed from stable paths.
  std::vector<PathMetrics> paths;
  for (int i = 0; i < 12; ++i) {
    paths.push_back(MakePath("p" + std::to_string(i), 50, 0.01, 9000));
  }
  const QualityTarget summed = ChooseQuality(paths);
  EXPECT_EQ(summed.usable_bandwidth_kbps, 108000);
  EXPECT_EQ(summed.bitrate_kbps, kMax4kPeakBitrateKbps);
  const QualityTarget direct = ChooseQualityForBandwidth(108000);
  EXPECT_EQ(summed.resolution, direct.resolution);
  EXPECT_EQ(summed.bitrate_kbps, direct.bitrate_kbps);
}

TEST(QualityPolicyTest, TransmittedPeakPricesOverheadIntoTheEncoderTarget) {
  // Without overhead the peak is the encoder target itself.
  EXPECT_EQ(MediaKbpsForTransmittedPeak(kMax4kPeakBitrateKbps, 0.0),
            kMax4kPeakBitrateKbps);
  // The wire also carries the overhead: at 60% overhead the encoder has to
  // stay under 5/8 of the peak, at 100% under half of it.
  EXPECT_EQ(MediaKbpsForTransmittedPeak(40000, 0.6), 25000);
  EXPECT_EQ(MediaKbpsForTransmittedPeak(kMax4kPeakBitrateKbps, 1.0),
            kMax4kPeakBitrateKbps / 2);
  // A negative ratio prices in no overhead instead of raising the target.
  EXPECT_EQ(MediaKbpsForTransmittedPeak(40000, -0.5), 40000);
  EXPECT_EQ(MediaKbpsForTransmittedPeak(0, 1.0), 0);
}

TEST(QualityPolicyTest, ChooseQualityHandlesDegenerateInputs) {
  const QualityTarget empty = ChooseQuality({});
  EXPECT_EQ(empty.resolution, VideoResolution::k720p);
  EXPECT_EQ(empty.bitrate_kbps, 0);
  EXPECT_EQ(empty.usable_bandwidth_kbps, 0);

  std::vector<PathMetrics> negative = {MakePath("bad", 50, 0.01, -100)};
  const QualityTarget clamped = ChooseQuality(negative);
  EXPECT_EQ(clamped.usable_bandwidth_kbps, 0);
  EXPECT_EQ(clamped.bitrate_kbps, 0);

  // A bottleneck above the path sum changes nothing; at the sum it clamps.
  std::vector<PathMetrics> pair = {MakePath("a", 50, 0.01, 8000),
                                   MakePath("b", 52, 0.01, 8000)};
  EXPECT_EQ(ChooseQuality(pair).usable_bandwidth_kbps, 16000);
  EXPECT_EQ(ChooseQuality(pair, 1000000).usable_bandwidth_kbps, 16000);
  EXPECT_EQ(ChooseQuality(pair, 16000).usable_bandwidth_kbps, 16000);
  const QualityTarget tighter = ChooseQuality(pair, 8000);
  EXPECT_EQ(tighter.usable_bandwidth_kbps, 8000);
  EXPECT_EQ(tighter.bitrate_kbps, 6400);
}

TEST(QualityPolicyTest, ResolutionMetadataIsConsistent) {
  EXPECT_EQ(MaxBitrateKbpsFor(VideoResolution::k720p), 3500);
  EXPECT_EQ(MaxBitrateKbpsFor(VideoResolution::k1080p), 8000);
  EXPECT_EQ(MaxBitrateKbpsFor(VideoResolution::k1440p), 20000);
  EXPECT_EQ(MaxBitrateKbpsFor(VideoResolution::k4k), kMax4kPeakBitrateKbps);
  const struct {
    VideoResolution resolution;
    int width;
    int height;
    const char* name;
  } rows[] = {
      {VideoResolution::k720p, 1280, 720, "720p"},
      {VideoResolution::k1080p, 1920, 1080, "1080p"},
      {VideoResolution::k1440p, 2560, 1440, "1440p"},
      {VideoResolution::k4k, 3840, 2160, "4k"},
  };
  for (const auto& row : rows) {
    EXPECT_EQ(ResolutionWidth(row.resolution), row.width);
    EXPECT_EQ(ResolutionHeight(row.resolution), row.height);
    EXPECT_STREQ(ResolutionName(row.resolution), row.name);
  }
}

TEST(QualityPolicyTest, FpsNeedsScaleLinearlyFromTheThirtyFpsCalibration) {
  // The step thresholds are the 30 fps needs; the ladder scales them.
  EXPECT_EQ(FpsNeedKbps(VideoResolution::k720p, 30), 3000);
  EXPECT_EQ(FpsNeedKbps(VideoResolution::k720p, 25), 2500);
  EXPECT_EQ(FpsNeedKbps(VideoResolution::k720p, 20), 2000);
  EXPECT_EQ(FpsNeedKbps(VideoResolution::k1080p, 30), 4500);
  EXPECT_EQ(FpsNeedKbps(VideoResolution::k1080p, 60), 9000);
  EXPECT_EQ(FpsNeedKbps(VideoResolution::k1440p, 30), 12000);
  EXPECT_EQ(FpsNeedKbps(VideoResolution::k4k, 30), 25000);
  EXPECT_EQ(FpsNeedKbps(VideoResolution::k4k, 60), 50000);
}

TEST(QualityPolicyTest, FpsLadderWalksOneRungAtATime) {
  // Above the floor the rungs sit 10 apart, below it 5, and 20 is hard.
  EXPECT_EQ(NextFpsDown(90), 80);
  EXPECT_EQ(NextFpsDown(60), 50);
  EXPECT_EQ(NextFpsDown(50), 40);
  EXPECT_EQ(NextFpsDown(41), 40);
  EXPECT_EQ(NextFpsDown(40), 30);
  EXPECT_EQ(NextFpsDown(30), 25);
  EXPECT_EQ(NextFpsDown(25), 20);
  EXPECT_EQ(NextFpsDown(20), 20);
  EXPECT_EQ(NextFpsUp(20, 60), 25);
  EXPECT_EQ(NextFpsUp(25, 60), 30);
  EXPECT_EQ(NextFpsUp(30, 60), 40);
  EXPECT_EQ(NextFpsUp(40, 60), 50);
  EXPECT_EQ(NextFpsUp(50, 60), 60);
  // Never past the start fps, and never up from the floor of a tight cap.
  EXPECT_EQ(NextFpsUp(50, 50), 50);
  EXPECT_EQ(NextFpsUp(30, 30), 30);
  EXPECT_EQ(NextFpsUp(20, 20), 20);
}

TEST(QualityPolicyTest, FpsNeverExceedsTheStartFramerate) {
  // The default cap is 30 fps: however rich the budget, the target stays at
  // the calibration framerate.
  EXPECT_EQ(ChooseQualityForBandwidth(40000).fps, 30);
  EXPECT_EQ(ChooseQualityForBandwidth(100000).fps, 30);
  // With a 60 fps start the whole ladder above the floor opens up.
  EXPECT_EQ(ChooseQualityForBandwidth(100000, 0, 60).fps, 60);
  EXPECT_EQ(ChooseQualityForBandwidth(62500, 0, 60).fps, 60);  // 4k needs 50k.
  EXPECT_EQ(ChooseQualityForBandwidth(62499, 0, 60).fps, 50);
  EXPECT_EQ(ChooseQualityForBandwidth(100000, 0, 90).fps, 90);
  // 80000 of budget at 4k: 100k would be needed for 120, 90 fits.
  EXPECT_EQ(ChooseQualityForBandwidth(100000, 0, 120).fps, 90);
  // 32000 of budget at 4k: 30 fps needs 25000, 40 would need 33333.
  EXPECT_EQ(ChooseQualityForBandwidth(40000, 0, 60).fps, 30);
}

TEST(QualityPolicyTest, FpsGivesWayBeforeResolutionAboveTheFloor) {
  // 16000 of media budget: 1440p is chosen, but 1440p at 60 fps would need
  // 24000, so the framerate pays: 50 would need 20000, 40 needs 16000.
  const QualityTarget want = ChooseQualityForBandwidth(20000, 0, 60);
  EXPECT_EQ(want.resolution, VideoResolution::k1440p);
  EXPECT_EQ(want.fps, 40);
  // 4800 of budget: 1080p fits at 30 fps (4500), so 30 it is, even at a
  // 60 fps start. The framerate never dips below the floor while a higher
  // resolution step can still give way.
  const QualityTarget tight = ChooseQualityForBandwidth(6000, 0, 60);
  EXPECT_EQ(tight.resolution, VideoResolution::k1080p);
  EXPECT_EQ(tight.fps, 30);
}

TEST(QualityPolicyTest, FpsDropsBelowThirtyOnlyWhen720p30CannotFit) {
  // The 720p@30 need is 3000 kbps of media budget (3750 usable before
  // overhead at the 80% share). At the threshold the framerate holds.
  const QualityTarget holds = ChooseQualityForBandwidth(3750, 0, 60);
  EXPECT_EQ(holds.resolution, VideoResolution::k720p);
  EXPECT_EQ(holds.fps, 30);
  EXPECT_EQ(holds.bitrate_kbps, 3000);
  // One kbps less and the ladder steps to 25.
  const QualityTarget step25 = ChooseQualityForBandwidth(3749, 0, 60);
  EXPECT_EQ(step25.resolution, VideoResolution::k720p);
  EXPECT_EQ(step25.fps, 25);
  EXPECT_EQ(step25.bitrate_kbps, 2999);
  // 2500 of budget is what 25 fps needs; below it the ladder reaches its
  // 20 fps hard floor and only the bitrate follows the budget further.
  const QualityTarget at25 = ChooseQualityForBandwidth(3125, 0, 60);
  EXPECT_EQ(at25.resolution, VideoResolution::k720p);
  EXPECT_EQ(at25.fps, 25);
  const QualityTarget at20 = ChooseQualityForBandwidth(3124, 0, 60);
  EXPECT_EQ(at20.resolution, VideoResolution::k720p);
  EXPECT_EQ(at20.fps, 20);
  const QualityTarget floor = ChooseQualityForBandwidth(2000, 0, 60);
  EXPECT_EQ(floor.resolution, VideoResolution::k720p);
  EXPECT_EQ(floor.fps, 20);
  EXPECT_EQ(floor.bitrate_kbps, 1600);
  // No resolution between 720p and 4k can produce a sub-floor framerate:
  // every step's 30 fps need equals the threshold it is chosen at.
  for (int usable = 0; usable <= 100000; usable += 11) {
    const QualityTarget target = ChooseQualityForBandwidth(usable, 0, 60);
    if (target.resolution != VideoResolution::k720p) {
      EXPECT_GE(target.fps, 30) << "usable " << usable;
    }
  }
}

TEST(QualityPolicyTest, The720pStepCapsTheBitrate) {
  // 4000 of media budget at the floor step: the 720p encoder cap of
  // 3500 kbps keeps the sender from crowding a small pipe, keyframe
  // included. The fps ladder is above the floor here: 720p at 40 fps needs
  // 4000, which the budget exactly affords.
  const QualityTarget capped = ChooseQualityForBandwidth(5000, 0, 60);
  EXPECT_EQ(capped.resolution, VideoResolution::k720p);
  EXPECT_EQ(capped.bitrate_kbps, 3500);
  EXPECT_EQ(capped.fps, 40);
}

TEST(QualityControllerTest, FpsWalksDownOneRungPerUpdateAndBackUpOnDwell) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);

  // Starved: 720p, and the fps ladder steps 60 -> 50 -> 40 -> 30 -> 25 -> 20
  // one rung per update.
  const int starved_update_ms = 100;
  for (int fps = 50; fps >= 20; fps -= (fps > 30 ? 10 : 5)) {
    controller.Update(1000, 0,
                      Timestamp::Millis(starved_update_ms * (60 - fps)));
    EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
    EXPECT_EQ(controller.target().fps, fps) << "fps " << fps;
  }
  // The floor holds however long the famine lasts.
  controller.Update(1000, 0, Timestamp::Millis(5000));
  EXPECT_EQ(controller.target().fps, 20);

  // A rich budget: the rungs come back, but only after the dwell.
  controller.Update(100000, 0, Timestamp::Millis(5100));
  EXPECT_EQ(controller.target().fps, 20);
  controller.Update(100000, 0, Timestamp::Millis(5300));
  EXPECT_EQ(controller.target().fps, 25);
  controller.Update(100000, 0, Timestamp::Millis(5500));
  EXPECT_EQ(controller.target().fps, 30);
  controller.Update(100000, 0, Timestamp::Millis(5700));
  EXPECT_EQ(controller.target().fps, 40);
  controller.Update(100000, 0, Timestamp::Millis(5900));
  EXPECT_EQ(controller.target().fps, 50);
  controller.Update(100000, 0, Timestamp::Millis(6100));
  EXPECT_EQ(controller.target().fps, 60);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
}

TEST(QualityControllerTest, ManualModeKeepsTheStartFramerate) {
  QualityControllerConfig config;
  config.fixed_resolution = VideoResolution::k1080p;
  config.start_fps = 60;
  QualityController controller(config);
  // However starved the budget, manual mode pins resolution and framerate
  // and only the bitrate follows.
  controller.Update(1000, 0, Timestamp::Millis(0));
  controller.Update(1000, 0, Timestamp::Millis(5000));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_EQ(controller.target().fps, 60);
  EXPECT_EQ(controller.target().bitrate_kbps, 800);
  EXPECT_FALSE(controller.bandwidth_limited());
}

TEST(QualityControllerTest, FpsDownStepWaitsForTheDownMargin) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  // Settle at 720p@30: 3750 of usable budget minus no overhead is 3000 of
  // media budget, exactly the 720p@30 need. The ladder comes down from the
  // 60 start to meet it, one rung per update.
  controller.Update(3750, 0, Timestamp::Millis(0));
  controller.Update(3750, 0, Timestamp::Millis(100));
  controller.Update(3750, 0, Timestamp::Millis(200));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.target().fps, 30);
  // A probe dip into the margin band (2400..3000) must not start an encoder
  // restart: the rung is given up only below 80% of its need.
  controller.Update(3375, 0, Timestamp::Millis(300));  // Budget 2700.
  EXPECT_EQ(controller.target().fps, 30);
  // A sustained famine below the margin (budget 2240 < 2400) takes the
  // filter and then the rung a few updates later, one rung.
  controller.Update(2800, 0, Timestamp::Millis(400));
  EXPECT_EQ(controller.target().fps, 30);
  controller.Update(2800, 0, Timestamp::Millis(500));
  EXPECT_EQ(controller.target().fps, 30);
  controller.Update(2800, 0, Timestamp::Millis(600));
  EXPECT_EQ(controller.target().fps, 25);
  // And back up only after the full need of 30 holds, filtered and then for
  // the dwell: 4000 of usable is 3200 of budget, above the 3000 need.
  controller.Update(4000, 0, Timestamp::Millis(700));
  EXPECT_EQ(controller.target().fps, 25);
  controller.Update(4000, 0, Timestamp::Millis(800));
  EXPECT_EQ(controller.target().fps, 25);
  controller.Update(4000, 0, Timestamp::Millis(900));
  EXPECT_EQ(controller.target().fps, 25);
  controller.Update(4000, 0, Timestamp::Millis(1000));
  EXPECT_EQ(controller.target().fps, 25);
  controller.Update(4000, 0, Timestamp::Millis(1100));
  EXPECT_EQ(controller.target().fps, 30);
}

TEST(QualityControllerTest, ClimbsOneStepPerDwell) {
  QualityController controller;
  controller.Update(40000, 0, Timestamp::Millis(0));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_TRUE(controller.changes().empty());
  EXPECT_TRUE(controller.bandwidth_limited());

  // Not enough dwell yet.
  controller.Update(40000, 0, Timestamp::Millis(100));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_TRUE(controller.changes().empty());

  // One step up after the full dwell; the step after that waits again.
  controller.Update(40000, 0, Timestamp::Millis(200));
  ASSERT_EQ(controller.changes().size(), 1u);
  EXPECT_EQ(controller.changes()[0].from, VideoResolution::k1080p);
  EXPECT_EQ(controller.changes()[0].to, VideoResolution::k1440p);
  EXPECT_EQ(controller.changes()[0].at.ms(), 200);
  EXPECT_EQ(controller.changes()[0].usable_kbps, 40000);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(controller.target().bitrate_kbps, 20000);  // 1440p max.

  controller.Update(40000, 0, Timestamp::Millis(400));
  ASSERT_EQ(controller.changes().size(), 2u);
  EXPECT_EQ(controller.changes()[1].from, VideoResolution::k1440p);
  EXPECT_EQ(controller.changes()[1].to, VideoResolution::k4k);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  EXPECT_EQ(controller.target().bitrate_kbps, 32000);
  EXPECT_TRUE(controller.bandwidth_limited());
}

TEST(QualityControllerTest, FourKTargetCapsBitrateAndStopsBeingBandwidthLimited) {
  QualityController controller;
  controller.Update(40000, 0, Timestamp::Millis(0));
  controller.Update(40000, 0, Timestamp::Millis(200));  // Up to 1440p.
  controller.Update(40000, 0, Timestamp::Millis(400));  // Up to 4K.
  EXPECT_EQ(controller.target().bitrate_kbps, 32000);
  EXPECT_TRUE(controller.bandwidth_limited());

  // Far more than 4K needs: the bitrate stops at the 4K peak, no further
  // change is recorded and more bandwidth is no longer asked for.
  controller.Update(100000, 0, Timestamp::Millis(600));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  EXPECT_EQ(controller.target().bitrate_kbps, kMax4kPeakBitrateKbps);
  EXPECT_FALSE(controller.bandwidth_limited());
  EXPECT_EQ(controller.changes().size(), 2u);
}

TEST(QualityControllerTest, StepsDownQuicklyWithinMargin) {
  QualityController controller;
  controller.Update(40000, 0, Timestamp::Millis(0));
  controller.Update(40000, 0, Timestamp::Millis(200));  // Up to 1440p.
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);

  // Bandwidth collapses: no dwell on the way down, but the ~200 ms input
  // filter has to see the collapse hold before the step goes out. The
  // bitrate follows the raw budget immediately.
  controller.Update(10000, 0, Timestamp::Millis(300));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(controller.target().bitrate_kbps, 8000);
  controller.Update(10000, 0, Timestamp::Millis(700));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  controller.Update(10000, 0, Timestamp::Millis(800));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  ASSERT_EQ(controller.changes().size(), 2u);
  EXPECT_EQ(controller.changes()[1].from, VideoResolution::k1440p);
  EXPECT_EQ(controller.changes()[1].to, VideoResolution::k1080p);
  EXPECT_EQ(controller.target().bitrate_kbps, 8000);
  EXPECT_TRUE(controller.bandwidth_limited());

  // 1080p holds while the budget stays above the 720p step's margin.
  controller.Update(10000, 0, Timestamp::Millis(900));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_EQ(controller.changes().size(), 2u);
}

TEST(QualityControllerTest, FixedResolutionOnlyAdaptsBitrate) {
  QualityControllerConfig config;
  config.fixed_resolution = VideoResolution::k1440p;
  QualityController controller(config);

  controller.Update(100000, 0, Timestamp::Millis(0));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(controller.target().bitrate_kbps, 20000);
  EXPECT_TRUE(controller.changes().empty());
  EXPECT_FALSE(controller.bandwidth_limited());

  controller.Update(2000, 0, Timestamp::Millis(100));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(controller.target().bitrate_kbps, 1600);
  EXPECT_FALSE(controller.bandwidth_limited());

  // Overhead larger than the bandwidth clamps the bitrate to zero.
  controller.Update(1000, 5000, Timestamp::Millis(200));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(controller.target().bitrate_kbps, 0);
  EXPECT_EQ(controller.changes().size(), 0u);
}

// Builds a health report the way the wire message arrives: a window of 60
// frames (2 s at 30 fps) with the given gap count, share and decode ratio.
ReceiveHealthInput HealthAt(double share, uint32_t incomplete_window,
                            double decode_ratio, uint32_t window_frames = 60) {
  ReceiveHealthInput health;
  health.health_share = share;
  health.window_frames = window_frames;
  health.incomplete_window = incomplete_window;
  health.decode_ratio = decode_ratio;
  return health;
}

TEST(QualityControllerTest, ReceiveHealthDowngradeWaitsForItsDwell) {
  QualityControllerConfig config;
  config.health_downgrade_dwell_ms = 500;
  QualityController controller(config);

  // A rich budget climbs to 4k while the stream reads healthy.
  Timestamp now = Timestamp::Millis(0);
  for (int i = 0; i < 10; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  EXPECT_FALSE(controller.health_hold());
  EXPECT_EQ(controller.changes().size(), 2u);

  // The picture dies at the receiver while the budget stays rich: frames
  // complete on the wire, the decoder shows almost none. Nothing happens
  // before the dwell - not even the bitrate cap moves, the resolution is
  // still 4k.
  for (int i = 0; i < 4; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  EXPECT_FALSE(controller.health_hold());

  // The dwell completes (the first sick update started the timer 500 ms
  // ago): one rung down, budget or no budget, and the bitrate follows the
  // new rung's cap - 1440p's 20000, not the 32000 the 4k budget would
  // pay. The hold blocks the ladder from climbing back.
  now += TimeDelta::Millis(100);
  controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(controller.target().bitrate_kbps, 20000);
  EXPECT_TRUE(controller.health_hold());
  ASSERT_EQ(controller.changes().size(), 3u);
  EXPECT_EQ(controller.changes()[2].from, VideoResolution::k4k);
  EXPECT_EQ(controller.changes()[2].to, VideoResolution::k1440p);
  now += TimeDelta::Millis(100);

  // Still sick one rung down: the next rung goes after the same dwell
  // again, until the 720p floor, which stays.
  for (int rung = 0; rung < 2; ++rung) {
    for (int i = 0; i < 4; ++i) {
      controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
      now += TimeDelta::Millis(100);
    }
    EXPECT_EQ(controller.target().resolution,
              rung == 0 ? VideoResolution::k1440p : VideoResolution::k1080p);
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.target().bitrate_kbps, 3500);  // The 720p encoder cap.
  // Below the floor there is nothing left to give up, and the hold keeps
  // the budget from climbing back on its own.
  for (int i = 0; i < 10; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
}

TEST(QualityControllerTest, ReceiveHealthGapFramesNeedDecodeConfirmation) {
  QualityControllerConfig config;
  config.health_downgrade_dwell_ms = 500;
  QualityController controller(config);

  // Settle at 1440p on a healthy stream.
  Timestamp now = Timestamp::Millis(0);
  for (int i = 0; i < 10; ++i) {
    controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);

  // A bandwidth ramp overruns a shared link: four gap frames in the
  // window while the picture is perfect. That is retransmission work, not
  // sickness - the rung stays, the hold never sets, however long it
  // lasts.
  for (int i = 0; i < 30; ++i) {
    controller.Update(20000, 0, now, HealthAt(0.93, 4, 0.96));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_FALSE(controller.health_hold());

  // The same gaps with the render share under the confirm bar are damage:
  // the rung goes after the dwell.
  for (int i = 0; i < 4; ++i) {
    controller.Update(20000, 0, now, HealthAt(0.93, 4, 0.79));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  now += TimeDelta::Millis(100);
  controller.Update(20000, 0, now, HealthAt(0.93, 4, 0.79));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_TRUE(controller.health_hold());
}

TEST(QualityControllerTest, ReceiveHealthRecoveryNeedsTheLongDwell) {
  QualityControllerConfig config;
  config.health_downgrade_dwell_ms = 500;
  config.health_recovery_dwell_ms = 2000;
  QualityController controller(config);

  // Climb to 1440p, lose the picture, give the rung up after the dwell.
  Timestamp now = Timestamp::Millis(0);
  controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
  now += TimeDelta::Millis(200);
  controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  now += TimeDelta::Millis(500);
  controller.Update(20000, 0, now, HealthAt(1.0, 0, 0.1));  // Timer starts.
  now += TimeDelta::Millis(500);
  controller.Update(20000, 0, now, HealthAt(1.0, 0, 0.1));  // Dwell fires.
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_TRUE(controller.health_hold());

  // Health comes back. The hold stays on for the whole recovery dwell even
  // though the budget asks for the rung back: slow recovery is what keeps
  // the policy from oscillating across the band.
  for (int i = 1; i <= 18; ++i) {
    const QualityTarget& target =
        controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
    EXPECT_EQ(target.resolution, VideoResolution::k1080p)
        << "at " << now.ms();
    EXPECT_TRUE(controller.health_hold());
    now += TimeDelta::Millis(100);
  }
  // 1800 ms of health: one update short of the dwell.
  controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
  EXPECT_TRUE(controller.health_hold());
  now += TimeDelta::Millis(100);

  // An unknown window (too few frames to judge) interrupts the recovery
  // count instead of counting towards it.
  controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0, 10));
  now += TimeDelta::Millis(100);
  for (int i = 1; i <= 19; ++i) {
    controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
    EXPECT_TRUE(controller.health_hold()) << "at " << now.ms();
    now += TimeDelta::Millis(100);
  }
  // 1900 ms since the restart: still one update short.
  controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
  EXPECT_TRUE(controller.health_hold());
  now += TimeDelta::Millis(100);

  // The dwell completes: the hold clears and the ladder climbs again on
  // its own dwell, one rung.
  controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
  EXPECT_FALSE(controller.health_hold());
  now += TimeDelta::Millis(200);
  const QualityTarget& target =
      controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
  EXPECT_EQ(target.resolution, VideoResolution::k1440p);
}

TEST(QualityControllerTest, HealthyStreamNeverDowngrades) {
  QualityController controller;
  Timestamp now = Timestamp::Millis(0);
  // Half a minute of perfect health at a rich budget: the resolution
  // follows the budget up, no health driven step ever fires, and no step
  // of any kind goes down.
  for (int i = 0; i < 300; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  EXPECT_FALSE(controller.health_hold());
  for (const QualityChange& change : controller.changes()) {
    EXPECT_LT(change.from, change.to);
  }

  // The occasional single gap frame of a healthy lossy stream is inside
  // the recovery band: neither timer moves, nothing fires. So are the
  // gap-frame bursts of a bandwidth ramp overrunning a shared link - the
  // picture is perfect (0.96 rendered), the wire repairs in the
  // background, and braking the ladder for that would brake exactly the
  // probing that climbs.
  for (int i = 0; i < 50; ++i) {
    controller.Update(40000, 0, now, HealthAt(0.98, 1, 0.87));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  EXPECT_FALSE(controller.health_hold());
  for (int i = 0; i < 50; ++i) {
    controller.Update(40000, 0, now, HealthAt(0.93, 4, 0.96));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  EXPECT_FALSE(controller.health_hold());
  for (int i = 0; i < 50; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0, 10));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  ReceiveHealthInput no_feed = HealthAt(1.0, 0, -1.0);
  for (int i = 0; i < 50; ++i) {
    controller.Update(40000, 0, now, no_feed);
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
  for (const QualityChange& change : controller.changes()) {
    EXPECT_LT(change.from, change.to);
  }
}

// ---------------------------------------------------------------------------
// Wire protocol edge cases
// ---------------------------------------------------------------------------

TEST(MultipathProtocolTest, FrameHeaderRejectsUnknownType) {
  const uint8_t payload[5] = {1, 2, 3, 4, 5};
  Buffer frame;
  PathFrameHeader header;
  header.type = PathFrameType::kHealth;  // The largest legal type.
  header.path_seq = 65535;
  header.session_id = 0xFFFFFFFFu;
  WritePathFrameHeader(header, payload, &frame);
  PathFrameHeader parsed;
  std::span<const uint8_t> parsed_payload;
  ASSERT_TRUE(ParsePathFrameHeader(frame, &parsed, &parsed_payload));
  EXPECT_EQ(parsed.type, PathFrameType::kHealth);
  EXPECT_EQ(parsed.path_seq, 65535);
  EXPECT_EQ(parsed.session_id, 0xFFFFFFFFu);
  ASSERT_EQ(parsed_payload.size(), 5u);
  EXPECT_EQ(parsed_payload[4], 5);

  // One past the largest type is not a multipath frame.
  frame[1] = static_cast<uint8_t>(PathFrameType::kHealth) + 1;
  EXPECT_FALSE(ParsePathFrameHeader(frame, &parsed, &parsed_payload));
  frame[1] = 0xFF;
  EXPECT_FALSE(ParsePathFrameHeader(frame, &parsed, &parsed_payload));
  // Shorter than the fixed header is rejected before anything else.
  EXPECT_FALSE(
      ParsePathFrameHeader(std::span(frame).first(kPathFrameHeaderSize - 1),
                           &parsed, &parsed_payload));
}

TEST(MultipathProtocolTest, FrameHeaderClearsBufferAndHandlesEmptyPayload) {
  Buffer frame;
  const uint8_t junk[7] = {9, 9, 9, 9, 9, 9, 9};
  frame.AppendData(junk, 7);
  PathFrameHeader header;  // Default type kProbe.
  // The writer replaces the buffer contents instead of appending.
  WritePathFrameHeader(header, {}, &frame);
  ASSERT_EQ(frame.size(), kPathFrameHeaderSize);
  PathFrameHeader parsed;
  std::span<const uint8_t> parsed_payload;
  ASSERT_TRUE(ParsePathFrameHeader(frame, &parsed, &parsed_payload));
  EXPECT_EQ(parsed.type, PathFrameType::kProbe);
  EXPECT_EQ(parsed.payload_length, 0u);
  EXPECT_TRUE(parsed_payload.empty());
}

TEST(MultipathProtocolTest, ControlMessagesValidateSizeAndFields) {
  Buffer out;
  HandshakeMessage handshake;
  WriteHandshake({1, 0, 1}, &out);
  ASSERT_TRUE(ParseHandshake(out, &handshake));
  EXPECT_EQ(handshake.step, 0);
  EXPECT_EQ(handshake.total_steps, 1);
  out.SetSize(kHandshakeSize - 1);
  EXPECT_FALSE(ParseHandshake(out, &handshake));
  out.SetSize(kHandshakeSize + 1);
  EXPECT_FALSE(ParseHandshake(out, &handshake));
  // The handshake step has to be inside the round trip count.
  WriteHandshake({1, 1, 1}, &out);
  EXPECT_FALSE(ParseHandshake(out, &handshake));
  WriteHandshake({1, 0, 0}, &out);
  EXPECT_FALSE(ParseHandshake(out, &handshake));

  PingMessage ping;
  WritePing({1, 2}, &out);
  ASSERT_TRUE(ParsePing(out, &ping));
  out.SetSize(kPingSize - 1);
  EXPECT_FALSE(ParsePing(out, &ping));
  out.SetSize(kPingSize + 1);
  EXPECT_FALSE(ParsePing(out, &ping));

  PingEchoMessage echo;
  WritePingEcho({1, 2, 3}, &out);
  ASSERT_TRUE(ParsePingEcho(out, &echo));
  out.SetSize(kPingEchoSize - 1);
  EXPECT_FALSE(ParsePingEcho(out, &echo));

  PathReportMessage report;
  // Zero counters are a valid first report.
  WriteReport({0, 0, 0, 0, 0, 0}, &out);
  ASSERT_TRUE(ParseReport(out, &report));
  out.SetSize(kReportSize - 1);
  EXPECT_FALSE(ParseReport(out, &report));

  InputMessage input;
  std::span<const uint8_t> body;
  const uint8_t payload[5] = {1, 2, 3, 4, 5};
  WriteInput(7, 8, payload, &out);
  ASSERT_TRUE(ParseInput(out, &input, &body));
  EXPECT_EQ(input.seq, 7u);
  EXPECT_EQ(input.send_time_us, 8);
  ASSERT_EQ(body.size(), 5u);
  WriteInput(7, 8, {}, &out);
  ASSERT_EQ(out.size(), kInputHeaderSize);
  ASSERT_TRUE(ParseInput(out, &input, &body));
  EXPECT_TRUE(body.empty());
  out.SetSize(kInputHeaderSize - 1);
  EXPECT_FALSE(ParseInput(out, &input, &body));

  uint32_t ack = 0;
  WriteInputAck(9, &out);
  ASSERT_TRUE(ParseInputAck(out, &ack));
  EXPECT_EQ(ack, 9u);
  out.SetSize(kInputAckSize - 1);
  EXPECT_FALSE(ParseInputAck(out, &ack));
  out.SetSize(kInputAckSize + 1);
  EXPECT_FALSE(ParseInputAck(out, &ack));
}

TEST(MultipathProtocolTest, FrameHealthRoundTripsAndValidates) {
  Buffer out;
  FrameHealthMessage message;
  message.frames_released = 713;
  message.frames_complete = 703;
  message.frames_repaired = 51;
  message.frames_incomplete = 10;
  message.incomplete_run = 2;
  message.health_per_mille = 986;
  message.window_frames = 60;
  message.incomplete_window = 1;
  message.pli_window = 3;
  message.decode_per_mille = 985;
  message.delay_min_ms = -33842216;
  message.delay_max_ms = -33842155;
  message.report_time_us = 12345678;
  WriteFrameHealth(message, &out);
  ASSERT_EQ(out.size(), kFrameHealthSize);

  FrameHealthMessage parsed;
  ASSERT_TRUE(ParseFrameHealth(out, &parsed));
  EXPECT_EQ(parsed.frames_released, message.frames_released);
  EXPECT_EQ(parsed.frames_complete, message.frames_complete);
  EXPECT_EQ(parsed.frames_repaired, message.frames_repaired);
  EXPECT_EQ(parsed.frames_incomplete, message.frames_incomplete);
  EXPECT_EQ(parsed.incomplete_run, message.incomplete_run);
  EXPECT_EQ(parsed.health_per_mille, message.health_per_mille);
  EXPECT_EQ(parsed.window_frames, message.window_frames);
  EXPECT_EQ(parsed.incomplete_window, message.incomplete_window);
  EXPECT_EQ(parsed.pli_window, message.pli_window);
  EXPECT_EQ(parsed.decode_per_mille, message.decode_per_mille);
  // The stamp base sits past the clock in practice: negative delays ride
  // the wire as their two's complement pattern.
  EXPECT_EQ(parsed.delay_min_ms, message.delay_min_ms);
  EXPECT_EQ(parsed.delay_max_ms, message.delay_max_ms);
  EXPECT_EQ(parsed.report_time_us, message.report_time_us);

  // Size is pinned, both directions of a mismatch are rejected.
  out.SetSize(kFrameHealthSize - 1);
  EXPECT_FALSE(ParseFrameHealth(out, &parsed));
  out.SetSize(kFrameHealthSize + 1);
  EXPECT_FALSE(ParseFrameHealth(out, &parsed));

  // The frame classes partition `released`, the share is a share, the
  // window counts are consistent, and the delay window is ordered. The
  // fields in order: released, complete, repaired, incomplete, run,
  // per mille, window, incomplete window, PLI window, decode per mille,
  // delay min, delay max, report time.
  WriteFrameHealth({10, 11, 0, 0, 0, 1000, 5, 0, 0, 1000, 0, 0, 0}, &out);
  EXPECT_FALSE(ParseFrameHealth(out, &parsed));
  WriteFrameHealth({10, 8, 9, 0, 0, 1000, 5, 0, 0, 1000, 0, 0, 0}, &out);
  EXPECT_FALSE(ParseFrameHealth(out, &parsed));
  WriteFrameHealth({10, 8, 0, 0, 0, 1001, 5, 0, 0, 1000, 0, 0, 0}, &out);
  EXPECT_FALSE(ParseFrameHealth(out, &parsed));
  WriteFrameHealth({10, 8, 0, 0, 0, 1000, 5, 6, 0, 1000, 0, 0, 0}, &out);
  EXPECT_FALSE(ParseFrameHealth(out, &parsed));
  WriteFrameHealth({10, 8, 0, 0, 0, 1000, 5, 0, 0, 1000, 7, 6, 0}, &out);
  EXPECT_FALSE(ParseFrameHealth(out, &parsed));

  // Zero counters are a valid first report, and 0xFFFF is the "no render
  // feed" sentinel, not a ratio.
  WriteFrameHealth({0, 0, 0, 0, 0, 1000, 0, 0, 0, 0xFFFF, 0, 0, 0}, &out);
  ASSERT_TRUE(ParseFrameHealth(out, &parsed));
  EXPECT_EQ(parsed.decode_per_mille, 0xFFFFu);
}

TEST(MultipathProtocolTest, ParityHeaderRejectsInvalidFields) {
  const uint8_t symbol[8] = {0, 1, 2, 3, 4, 5, 6, 7};
  ParityMessage base;
  base.ssrc = 1;
  base.rtp_timestamp = 2;
  base.first_seq = 100;
  base.media_count = 4;
  base.parity_count = 3;
  base.parity_index = 0;
  base.symbol_length = 8;
  base.last_packet_length = 0;
  base.last_group_of_frame = true;

  Buffer payload;
  WriteParityHeader(base, &payload);
  payload.AppendData(symbol, 8);
  ParityMessage parsed;
  std::span<const uint8_t> parsed_symbol;
  ASSERT_TRUE(ParseParityHeader(payload, &parsed, &parsed_symbol));
  EXPECT_EQ(parsed.first_seq, 100);
  EXPECT_TRUE(parsed.last_group_of_frame);
  ASSERT_EQ(parsed_symbol.size(), 8u);
  EXPECT_EQ(parsed_symbol[7], 7);

  const auto parse_invalid = [&](const ParityMessage& message,
                                 size_t symbol_bytes) {
    Buffer bad;
    WriteParityHeader(message, &bad);
    bad.AppendData(symbol, symbol_bytes);
    ParityMessage ignored;
    std::span<const uint8_t> ignored_symbol;
    return ParseParityHeader(bad, &ignored, &ignored_symbol);
  };
  ParityMessage no_media = base;
  no_media.media_count = 0;
  EXPECT_FALSE(parse_invalid(no_media, 8));
  ParityMessage no_parity = base;
  no_parity.parity_count = 0;
  EXPECT_FALSE(parse_invalid(no_parity, 8));
  ParityMessage bad_index = base;
  bad_index.parity_index = 3;  // Equal to parity_count.
  EXPECT_FALSE(parse_invalid(bad_index, 8));
  ParityMessage oversized = base;
  oversized.media_count = 253;  // 253 media + 3 parity exceeds GF(2^8).
  EXPECT_FALSE(parse_invalid(oversized, 8));
  ParityMessage zero_symbol = base;
  zero_symbol.symbol_length = 0;
  EXPECT_FALSE(parse_invalid(zero_symbol, 8));
  ParityMessage short_symbol = base;
  EXPECT_FALSE(parse_invalid(short_symbol, 7));  // One byte missing.
  EXPECT_FALSE(parse_invalid(base, 0));          // Header without a symbol.

  // The flag byte means true only when it is exactly 1.
  Buffer flagged;
  WriteParityHeader(base, &flagged);
  flagged.AppendData(symbol, 8);
  flagged[20] = 2;
  ASSERT_TRUE(ParseParityHeader(flagged, &parsed, &parsed_symbol));
  EXPECT_FALSE(parsed.last_group_of_frame);
}

TEST(ReedSolomonCoderTest, DecodeWithoutMediaLossNeedsNoParity) {
  std::mt19937 rng(3);
  const std::vector<std::vector<uint8_t>> original = RandomSymbols(5, 100, rng);
  std::vector<ReedSolomonCoder::Symbol> media;
  for (const auto& symbol : original) {
    media.emplace_back(symbol);
  }
  EXPECT_TRUE(ReedSolomonCoder::Encode(media, 0).empty());
  std::vector<std::vector<uint8_t>> restored_storage(
      5, std::vector<uint8_t>(100));
  std::vector<ReedSolomonCoder::MutableSymbol> restored;
  for (auto& symbol : restored_storage) {
    restored.emplace_back(symbol);
  }
  // No parity at all, but nothing to restore.
  EXPECT_TRUE(ReedSolomonCoder::Decode(media, {}, restored));
  // Lost parity alone never blocks a complete media set.
  std::vector<ReedSolomonCoder::Symbol> erased_parity(2);
  EXPECT_TRUE(ReedSolomonCoder::Decode(media, erased_parity, restored));
}

// ---------------------------------------------------------------------------
// Receiver reassembly under loss and reorder, directly on PathReassembler
// ---------------------------------------------------------------------------

struct DeliveredRtp {
  uint16_t sequence = 0;
  bool recovered = false;
  int64_t arrival_ms = 0;
  std::vector<uint8_t> bytes;
};

class ReassemblyRig {
 public:
  explicit ReassemblyRig(ReassemblerConfig config = ReassemblerConfig())
      : reassembler_(config, [this](std::span<const uint8_t> rtp,
                                    Timestamp arrival, bool recovered) {
          DeliveredRtp delivery;
          delivery.sequence = GetBE16(rtp.subspan(2, 2));
          delivery.recovered = recovered;
          delivery.arrival_ms = arrival.ms();
          delivery.bytes.assign(rtp.begin(), rtp.end());
          deliveries_.push_back(std::move(delivery));
        }) {}

  PathReassembler& reassembler() { return reassembler_; }
  const std::vector<DeliveredRtp>& deliveries() const { return deliveries_; }

 private:
  PathReassembler reassembler_;
  std::vector<DeliveredRtp> deliveries_;
};

Buffer MakeParityPayload(const ParityMessage& message,
                         std::span<const uint8_t> symbol) {
  Buffer payload;
  WriteParityHeader(message, &payload);
  payload.AppendData(symbol.data(), symbol.size());
  return payload;
}

// The symbol set the sender encodes parity over: every packet prefixed
// with its two byte size, zero padded to the longest prefixed packet of
// the group.
std::vector<Buffer> PaddedForCoding(const std::vector<Buffer>& media) {
  size_t symbol_length = 0;
  for (const Buffer& packet : media) {
    symbol_length = std::max(symbol_length, packet.size() + 2);
  }
  std::vector<Buffer> padded;
  for (const Buffer& packet : media) {
    Buffer symbol;
    symbol.AppendData(static_cast<uint8_t>(packet.size() >> 8));
    symbol.AppendData(static_cast<uint8_t>(packet.size() & 0xFF));
    symbol.AppendData(packet);
    symbol.SetSize(symbol_length);
    std::fill(symbol.begin() + static_cast<std::ptrdiff_t>(packet.size() + 2),
              symbol.end(), 0);
    padded.push_back(std::move(symbol));
  }
  return padded;
}

std::vector<ReedSolomonCoder::Symbol> ToSymbols(
    const std::vector<Buffer>& packets) {
  std::vector<ReedSolomonCoder::Symbol> symbols;
  for (const Buffer& packet : packets) {
    symbols.emplace_back(packet.data(), packet.size());
  }
  return symbols;
}

TEST(PathReassemblerTest, ReleasesCompleteFrameFromOutOfOrderArrivals) {
  ReassemblyRig rig;
  const uint32_t ts = 1000;
  const Buffer p10 = MakeRtpPacket(10, ts, false, 1200);
  const Buffer p11 = MakeRtpPacket(11, ts, false, 1200);
  const Buffer p12 = MakeRtpPacket(12, ts, true, 700);
  // Path delays scramble the order: 11 first, then 10.
  rig.reassembler().OnMediaPacket(p11, Timestamp::Millis(0));
  rig.reassembler().OnMediaPacket(p10, Timestamp::Millis(1));
  // Nothing is released before the frame end is known.
  EXPECT_TRUE(rig.deliveries().empty());
  rig.reassembler().OnMediaPacket(p12, Timestamp::Millis(2));

  ASSERT_EQ(rig.deliveries().size(), 3u);
  // Delivered in sequence order despite the reversed arrival order.
  EXPECT_EQ(rig.deliveries()[0].sequence, 10);
  EXPECT_EQ(rig.deliveries()[1].sequence, 11);
  EXPECT_EQ(rig.deliveries()[2].sequence, 12);
  for (const DeliveredRtp& delivery : rig.deliveries()) {
    EXPECT_FALSE(delivery.recovered);
  }
  const ReassemblerStats stats = rig.reassembler().stats();
  EXPECT_EQ(stats.frames_released, 1u);
  EXPECT_EQ(stats.frames_complete, 1u);
  EXPECT_EQ(stats.frames_incomplete, 0u);
  EXPECT_EQ(stats.media_packets, 3u);
  EXPECT_EQ(stats.pending_packets, 0u);
}

TEST(PathReassemblerTest, RepairsLostLastPacketFromParity) {
  ReassemblyRig rig;
  const uint32_t ts = 5000;
  const Buffer p0 = MakeRtpPacket(0, ts, false, 1200);
  const Buffer p1 = MakeRtpPacket(1, ts, false, 1200);
  const Buffer p2 = MakeRtpPacket(2, ts, true, 700);
  std::vector<Buffer> media;
  media.emplace_back(p0.data(), p0.size());
  media.emplace_back(p1.data(), p1.size());
  media.emplace_back(p2.data(), p2.size());
  const std::vector<Buffer> padded = PaddedForCoding(media);
  const std::vector<std::vector<uint8_t>> parity =
      ReedSolomonCoder::Encode(ToSymbols(padded), 3);
  ASSERT_EQ(parity.size(), 3u);

  // The marker packet takes the slowest path and is lost.
  rig.reassembler().OnMediaPacket(p0, Timestamp::Millis(100));
  rig.reassembler().OnMediaPacket(p1, Timestamp::Millis(102));
  for (int j = 0; j < 3; ++j) {
    ParityMessage message;
    message.ssrc = kTestSsrc;
    message.rtp_timestamp = ts;
    message.first_seq = 0;
    message.media_count = 3;
    message.parity_count = 3;
    message.parity_index = j;
    // The symbols are length prefixed whole RTP packets, zero padded.
    message.symbol_length = static_cast<uint16_t>(padded[0].size());
    message.last_group_of_frame = true;
    rig.reassembler().OnParity(MakeParityPayload(message, parity[j]),
                               Timestamp::Millis(104 + 2 * j));
  }

  // The group went quiet at 108 + 10; before the straggler grace runs out
  // the frame stays pending.
  EXPECT_EQ(rig.reassembler().Pump(Timestamp::Millis(108)).ms(), 118);
  EXPECT_TRUE(rig.deliveries().empty());

  rig.reassembler().Pump(Timestamp::Millis(120));
  ASSERT_EQ(rig.deliveries().size(), 3u);
  EXPECT_EQ(rig.deliveries()[0].sequence, 0);
  EXPECT_EQ(rig.deliveries()[1].sequence, 1);
  EXPECT_EQ(rig.deliveries()[2].sequence, 2);
  EXPECT_FALSE(rig.deliveries()[0].recovered);
  EXPECT_TRUE(rig.deliveries()[2].recovered);
  // The repaired packet is the original 712 byte RTP packet, marker included.
  EXPECT_EQ(rig.deliveries()[2].bytes.size(), p2.size());
  EXPECT_EQ(rig.deliveries()[2].bytes,
            std::vector<uint8_t>(p2.begin(), p2.end()));
  EXPECT_TRUE((rig.deliveries()[2].bytes[1] & 0x80) != 0);

  const ReassemblerStats stats = rig.reassembler().stats();
  EXPECT_EQ(stats.frames_released, 1u);
  EXPECT_EQ(stats.frames_complete, 1u);
  EXPECT_EQ(stats.frames_repaired, 1u);
  EXPECT_EQ(stats.frames_incomplete, 0u);
  EXPECT_EQ(stats.packets_recovered, 1u);
  EXPECT_EQ(stats.group_decodes, 1u);
  EXPECT_EQ(stats.group_decode_failures, 0u);
}

TEST(PathReassemblerTest, HoldsDamagedFrameThenReleasesGapAndPassesLateStraggler) {
  // A pinned short hold: this test is about the hold-then-release-gaps
  // mechanics, not about the production hold length.
  ReassemblerConfig config;
  config.frame_hold_ms = 60;
  ReassemblyRig rig(config);
  const uint32_t ts = 7000;
  std::vector<Buffer> media;
  for (int i = 0; i < 4; ++i) {
    media.push_back(MakeRtpPacket(i, ts, i == 3, i == 3 ? 700 : 1200));
  }
  const std::vector<Buffer> padded = PaddedForCoding(media);
  const std::vector<std::vector<uint8_t>> parity =
      ReedSolomonCoder::Encode(ToSymbols(padded), 2);
  ASSERT_EQ(parity.size(), 2u);

  // Two media packets are lost; only the first parity packet makes it.
  rig.reassembler().OnMediaPacket(media[0], Timestamp::Millis(100));
  rig.reassembler().OnMediaPacket(media[3], Timestamp::Millis(102));
  ParityMessage message;
  message.ssrc = kTestSsrc;
  message.rtp_timestamp = ts;
  message.first_seq = 0;
  message.media_count = 4;
  message.parity_count = 2;
  message.parity_index = 0;
  message.symbol_length = static_cast<uint16_t>(padded[0].size());
  message.last_packet_length = static_cast<uint16_t>(media[3].size());
  message.last_group_of_frame = true;
  rig.reassembler().OnParity(MakeParityPayload(message, parity[0]),
                             Timestamp::Millis(105));

  // The parity cannot cover the losses: only the frame hold deadline can
  // end the wait, so the pump points at first arrival + 60 ms.
  EXPECT_EQ(rig.reassembler().Pump(Timestamp::Millis(110)).ms(), 160);
  EXPECT_TRUE(rig.deliveries().empty());

  rig.reassembler().Pump(Timestamp::Millis(160));
  ASSERT_EQ(rig.deliveries().size(), 2u);
  EXPECT_EQ(rig.deliveries()[0].sequence, 0);
  EXPECT_EQ(rig.deliveries()[1].sequence, 3);
  const ReassemblerStats stats = rig.reassembler().stats();
  EXPECT_EQ(stats.frames_released, 1u);
  EXPECT_EQ(stats.frames_complete, 0u);
  EXPECT_EQ(stats.frames_incomplete, 1u);
  EXPECT_EQ(stats.packets_recovered, 0u);

  // One of the missing packets turns up late: it is passed through at once
  // for the RTP stack to dedupe, not held again.
  rig.reassembler().OnMediaPacket(media[1], Timestamp::Millis(300));
  ASSERT_EQ(rig.deliveries().size(), 3u);
  EXPECT_EQ(rig.deliveries()[2].sequence, 1);
  EXPECT_FALSE(rig.deliveries()[2].recovered);
  const ReassemblerStats after = rig.reassembler().stats();
  EXPECT_EQ(after.media_packets, 2u);
  EXPECT_EQ(after.duplicate_packets, 0u);
}

TEST(PathReassemblerTest, CountsDuplicateMediaWithoutRedelivering) {
  ReassemblyRig rig;
  const Buffer first = MakeRtpPacket(5, 100, false, 1200);
  rig.reassembler().OnMediaPacket(first, Timestamp::Millis(0));
  rig.reassembler().OnMediaPacket(first, Timestamp::Millis(1));
  const Buffer last = MakeRtpPacket(6, 100, true, 900);
  rig.reassembler().OnMediaPacket(last, Timestamp::Millis(2));

  ASSERT_EQ(rig.deliveries().size(), 2u);
  EXPECT_EQ(rig.deliveries()[0].sequence, 5);
  EXPECT_EQ(rig.deliveries()[1].sequence, 6);
  const ReassemblerStats stats = rig.reassembler().stats();
  EXPECT_EQ(stats.media_packets, 2u);
  EXPECT_EQ(stats.duplicate_packets, 1u);
  EXPECT_EQ(stats.frames_complete, 1u);
  EXPECT_EQ(stats.frames_incomplete, 0u);
}

TEST(PathReassemblerTest, OtherRtpPassesThroughAndInvalidMediaIsIgnored) {
  ReassemblyRig rig;
  const Buffer rtx = MakeRtpPacket(0, 0, false, 100, kTestRtxPayloadType);
  rig.reassembler().OnOtherRtp(rtx, Timestamp::Millis(5));
  ASSERT_EQ(rig.deliveries().size(), 1u);
  EXPECT_EQ(rig.deliveries()[0].sequence, 0);
  EXPECT_FALSE(rig.deliveries()[0].recovered);

  // Too short to carry an RTP header: ignored.
  const Buffer short_packet = Buffer::CreateUninitializedWithSize(10);
  rig.reassembler().OnMediaPacket(short_packet, Timestamp::Millis(6));
  // Wrong RTP version: ignored.
  Buffer bad_version = Buffer::CreateUninitializedWithSize(12);
  bad_version[0] = 0x00;
  rig.reassembler().OnMediaPacket(bad_version, Timestamp::Millis(7));

  const ReassemblerStats stats = rig.reassembler().stats();
  EXPECT_EQ(stats.media_packets, 0u);
  EXPECT_EQ(stats.frames_released, 0u);
  EXPECT_EQ(rig.deliveries().size(), 1u);
}

TEST(PathReassemblerTest, ReceiveHealthShareTracksWindowRunAndSlide) {
  ReassemblerConfig config;
  config.frame_hold_ms = 60;
  ReassemblyRig rig(config);

  // Three complete frames, released as soon as their marker arrives.
  for (int frame = 0; frame < 3; ++frame) {
    const uint32_t ts = 1000 + frame * 3000;
    const int64_t at = 800 + frame * 50;
    rig.reassembler().OnMediaPacket(
        MakeRtpPacket(frame * 3 + 0, ts, false, 1200), Timestamp::Millis(at));
    rig.reassembler().OnMediaPacket(
        MakeRtpPacket(frame * 3 + 1, ts, false, 1200), Timestamp::Millis(at + 1));
    rig.reassembler().OnMediaPacket(
        MakeRtpPacket(frame * 3 + 2, ts, true, 700), Timestamp::Millis(at + 2));
  }
  ReceiveHealthStats health = rig.reassembler().Health(Timestamp::Millis(950));
  EXPECT_EQ(health.window_frames, 3u);
  EXPECT_EQ(health.window_incomplete, 0u);
  EXPECT_DOUBLE_EQ(health.health_share, 1.0);
  EXPECT_EQ(health.incomplete_run, 0u);

  // Two damaged frames: the middle packet of each never arrives and there
  // is no parity, so the hold deadline releases them with a gap.
  for (int frame = 0; frame < 2; ++frame) {
    const uint32_t ts = 10000 + frame * 3000;
    const int64_t at = 1000 + frame * 500;
    const uint16_t base = static_cast<uint16_t>(9 + frame * 3);
    rig.reassembler().OnMediaPacket(MakeRtpPacket(base, ts, false, 1200),
                                    Timestamp::Millis(at));
    rig.reassembler().OnMediaPacket(MakeRtpPacket(base + 2, ts, true, 700),
                                    Timestamp::Millis(at + 2));
    // The hold deadline of the frame is first arrival + 60 ms.
    rig.reassembler().Pump(Timestamp::Millis(at + 61));
  }
  health = rig.reassembler().Health(Timestamp::Millis(1600));
  EXPECT_EQ(health.window_frames, 5u);
  EXPECT_EQ(health.window_incomplete, 2u);
  EXPECT_NEAR(health.health_share, 3.0 / 5.0, 1e-9);
  EXPECT_EQ(health.incomplete_run, 2u);

  // The window slides by wall time, not by release time: a stream whose
  // frames stopped coming out drains its window instead of resting on the
  // good frames of the past. An empty window is no evidence of sickness;
  // the trailing run of gaps stays.
  health = rig.reassembler().Health(Timestamp::Millis(3800));
  EXPECT_EQ(health.window_frames, 0u);
  EXPECT_EQ(health.window_incomplete, 0u);
  EXPECT_DOUBLE_EQ(health.health_share, 1.0);
  EXPECT_EQ(health.incomplete_run, 2u);
}

// ---------------------------------------------------------------------------
// Transport level: reorder and the aggregate media rate cap
// ---------------------------------------------------------------------------

TEST(PathTransportTest, JitterReorderingAcrossPathsKeepsDeliveryInOrder) {
  std::map<std::string, std::pair<int, int>> paths = {
      {"fast", {5000, 20}}, {"slow", {5000, 40}}};
  std::vector<SchedulerPath> scheduler_paths;
  for (const auto& [id, rate_delay] : paths) {
    SchedulerPath path;
    path.id = id;
    path.rate_kbps = rate_delay.first;
    scheduler_paths.push_back(path);
  }
  TransportPair pair(MakeSchedulerConfig(), paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);
  // 12 ms of delay spread plus jitter reorders arrivals across the paths.
  pair.network().set_jitter(6);

  uint16_t sequence = 0;
  const int kFrames = 5;
  for (int frame = 0; frame < kFrames; ++frame) {
    for (int packet = 0; packet < 6; ++packet) {
      const bool marker = packet == 5;
      pair.scheduler().EnqueueRtp(
          MakeRtpPacket(sequence, frame * 3000, marker, marker ? 900 : 1200),
          PacketOptions(), Timestamp::Millis(pair.now_ms()));
      ++sequence;
    }
    pair.RunUntil(pair.now_ms() + 33);
  }
  pair.RunUntil(pair.now_ms() + 170);

  const std::vector<uint16_t> sequences = DeliveredSequences(pair);
  // A packet repaired from parity while the real one is still in flight, or
  // a straggler of an already released frame, can be handed over twice: the
  // RTP stack dedupes. So nothing may be missing and the first copy of
  // every packet must arrive in order.
  ASSERT_GE(sequences.size(), 30u);
  std::vector<bool> seen(30, false);
  std::vector<uint16_t> first_occurrences;
  for (uint16_t seq : sequences) {
    ASSERT_LT(seq, 30u) << "unexpected sequence " << seq;
    if (!seen[seq]) {
      seen[seq] = true;
      first_occurrences.push_back(seq);
    }
  }
  for (size_t i = 0; i < first_occurrences.size(); ++i) {
    EXPECT_EQ(first_occurrences[i], i) << "i=" << i;
  }
  const ReassemblerStats stats = pair.reassembler().stats();
  EXPECT_EQ(stats.frames_released, 5u);
  EXPECT_EQ(stats.frames_complete, 5u);
  EXPECT_EQ(stats.frames_incomplete, 0u);
  EXPECT_EQ(stats.group_decode_failures, 0u);
  // Reordering never waits for the frame deadline: the hold stays well
  // below the 60 ms limit.
  EXPECT_GT(stats.max_hold_ms, 0);
  EXPECT_LE(stats.max_hold_ms, 55);
}

TEST(PathTransportTest, MediaRateCapBoundsSentBytesAndControlBypassesIt) {
  std::map<std::string, std::pair<int, int>> paths = {{"a", {10000, 20}}};
  std::vector<SchedulerPath> scheduler_paths;
  SchedulerPath path;
  path.id = "a";
  path.rate_kbps = 10000;
  scheduler_paths.push_back(path);
  PathScheduler::Config config = MakeSchedulerConfig();
  // Keep the queue: the cap, not stale frame handling, holds traffic back.
  config.frame_max_age_ms = 10000;
  TransportPair pair(config, paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);
  const int kCapKbps = 2000;
  pair.scheduler().SetMediaRateCapKbps(kCapKbps);
  EXPECT_EQ(pair.scheduler().media_rate_cap_kbps(), kCapKbps);
  EXPECT_EQ(pair.scheduler().TotalRateKbps(), 10000);

  const int64_t start = pair.now_ms();
  uint16_t sequence = 0;
  for (int frame = 0; frame < 60; ++frame) {
    for (int packet = 0; packet < 2; ++packet) {
      const bool marker = packet == 1;
      pair.scheduler().EnqueueRtp(
          MakeRtpPacket(sequence++, frame * 3000, marker, marker ? 800 : 1200),
          PacketOptions(), Timestamp::Millis(start));
    }
  }
  // Control traffic ignores both the media queue and the cap.
  const uint8_t control[40] = {};
  pair.scheduler().EnqueueRtcp(control, Timestamp::Millis(start));
  EXPECT_EQ(pair.network().sent_packets("a"), 1u);
  EXPECT_EQ(pair.rtp_sent(), 0u);
  EXPECT_EQ(pair.scheduler().stats().control_bytes,
            40u + kPathFrameHeaderSize);

  pair.RunUntil(start + 200);

  const SchedulerStats stats = pair.scheduler().stats();
  const int64_t capped_bytes = stats.media_bytes + stats.parity_bytes +
                               stats.rtx_bytes + stats.padding_bytes;
  // 2000 kbps = 250 bytes per millisecond, and the cap bucket starts empty.
  const int64_t budget = kCapKbps * 125 * 200 / 1000;
  EXPECT_GT(capped_bytes, 0);
  EXPECT_LE(capped_bytes, budget + 1300) << capped_bytes << " of " << budget;
  // The cap really is binding: none of the 121200 offered media bytes
  // could all leave.
  EXPECT_LT(capped_bytes, 121200);
  EXPECT_GT(stats.queued_packets, 0u);
  EXPECT_GT(stats.queue_time_ms, 0);
}

}  // namespace
}  // namespace multipath
}  // namespace webrtc
