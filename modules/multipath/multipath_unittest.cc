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
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "modules/multipath/erasure_coder.h"
#include "modules/multipath/lease_client.h"
#include "modules/multipath/lease_types.h"
#include "modules/multipath/multipath_protocol.h"
#include "modules/multipath/path_controller.h"
#include "modules/multipath/path_pool.h"
#include "modules/multipath/path_reassembler.h"
#include "modules/multipath/path_scheduler.h"
#include "modules/multipath/path_selector.h"
#include "modules/multipath/path_session.h"
#include "modules/multipath/path_stability.h"
#include "modules/multipath/quality_policy.h"
#include "modules/multipath/simulated_pipeline.h"
#include "modules/multipath/testing/fake_lease_server.h"
#include "rtc_base/byte_order.h"
#include "rtc_base/task_queue_for_test.h"
#include "system_wrappers/include/clock.h"
#include "test/create_test_field_trials.h"
#include "test/gtest.h"

namespace webrtc {
namespace multipath {
namespace {

using webrtc::multipath::testing::FakeLeaseServer;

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
  // The connect grace is off: this exercise is about aging once media
  // flows, which is the regime the grace hands over to.
  config.aging_grace_ms = 0;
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

// While the set is still connecting the queued key frames survive: the
// aging grace holds the queue head until media has been flowing for a
// stretch, so the first frame the display waits for is not thrown away
// before the first probe window can carry it.
TEST(PathTransportTest, ConnectPhaseQueuesSurviveTheAgingGrace) {
  std::map<std::string, std::pair<int, int>> paths = {{"a", {2000, 20}}};
  std::vector<SchedulerPath> scheduler_paths;
  SchedulerPath only;
  only.id = "a";
  only.rate_kbps = 2000;
  scheduler_paths.push_back(only);
  PathScheduler::Config config = MakeSchedulerConfig();
  config.frame_max_age_ms = 150;
  // The default grace: 400 ms after the first media packet.
  TransportPair pair(config, paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);

  uint16_t sequence = 0;
  const int64_t start = pair.now_ms();
  // One huge frame: it cannot drain within the grace, and the frames
  // behind it would be the ones aging off without the grace.
  for (int packet = 0; packet < 140; ++packet) {
    pair.scheduler().EnqueueRtp(
        MakeRtpPacket(sequence++, 1000, packet == 139, 1200), PacketOptions(),
        Timestamp::Millis(start));
  }
  // Inside the grace - media went out, the queue head is way past the
  // age limit, and nothing is dropped: this is the connect phase, the
  // frames in the queue are the ones the receiver waits for.
  pair.RunUntil(start + 300);
  EXPECT_EQ(pair.scheduler().stats().stale_frames_dropped, 0u);
  // Past the grace the age limit bites again: the queue head is
  // abandoned so the fresher frames behind it get the wire.
  pair.RunUntil(start + 900);
  EXPECT_GE(pair.scheduler().stats().stale_frames_dropped, 1u);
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
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  config.fps_protected_resolution_confirm_ms = 0;
  config.fps_up_window_ms = 200;
  config.fps_up_confirm_windows = 1;
  QualityController controller(config);

  // Starved: the first update takes the resolution to its floor (the
  // budget is under the 1080p margin by far) and the fps ladder steps
  // 60 -> 50 -> 40 -> 30 -> 25 -> 20 one rung per update.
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

  // A rich budget: the rungs come back, one per filled surplus window.
  // 40000 usable is a 32000 media budget - over 1.1x of every 720p rung's
  // need up to 60 fps, but not of the 4k one.
  controller.Update(40000, 0, Timestamp::Millis(5100));
  EXPECT_EQ(controller.target().fps, 20);
  controller.Update(40000, 0, Timestamp::Millis(5300));
  EXPECT_EQ(controller.target().fps, 25);
  controller.Update(40000, 0, Timestamp::Millis(5500));
  EXPECT_EQ(controller.target().fps, 30);
  controller.Update(40000, 0, Timestamp::Millis(5700));
  EXPECT_EQ(controller.target().fps, 40);
  controller.Update(40000, 0, Timestamp::Millis(5900));
  EXPECT_EQ(controller.target().fps, 50);
  controller.Update(40000, 0, Timestamp::Millis(6100));
  EXPECT_EQ(controller.target().fps, 60);
  // Even a 40000 kbps budget cannot take the 4k step at a 60 fps start:
  // the transmitted peak of 40 Mbps prices the 4k media budget at 32000,
  // and 4k at 60 fps needs 50000. The stream holds 1440p at the full 60.
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
}

// The regression this guards against: a 60 fps session upgrades the
// resolution to a step the budget carries only at a lower framerate, and
// the fps ladder walks down with no bandwidth problem to show for it. The
// step up has to pay for the start framerate, and after the upgrade the
// framerate holds.
TEST(QualityControllerTest, ResolutionUpgradeNeverCostsFramerate) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);

  // 24000 kbps of usable, no overhead: a media budget of 19200. That is
  // above the 1440p threshold (12000) - the old policy upgraded to 1440p -
  // but 1440p at 60 fps needs 24000, so the step waits and the session
  // stays at 1080p@60.
  controller.Update(24000, 0, Timestamp::Millis(0));
  controller.Update(24000, 0, Timestamp::Millis(200));
  controller.Update(24000, 0, Timestamp::Millis(400));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_EQ(controller.target().fps, 60);

  // The same budget far above the 4k threshold, at a bandwidth the
  // transmitted peak caps: the 4k step still waits, at any dwell.
  QualityController rich(config);
  rich.Update(100000, 0, Timestamp::Millis(0));
  rich.Update(100000, 0, Timestamp::Millis(200));
  rich.Update(100000, 0, Timestamp::Millis(400));
  EXPECT_EQ(rich.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(rich.target().fps, 60);

  // A budget that does pay for the next step at 60 fps takes it, and the
  // framerate stays: 40000 usable is a 32000 media budget, 1440p@60 needs
  // 24000.
  QualityController affordable(config);
  affordable.Update(40000, 0, Timestamp::Millis(0));
  affordable.Update(40000, 0, Timestamp::Millis(200));
  affordable.Update(40000, 0, Timestamp::Millis(400));
  EXPECT_EQ(affordable.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(affordable.target().fps, 60);
}

// A budget below the next step's need at the start framerate parks the
// stream on the step below, at the full framerate, instead of taking the
// step and giving the framerate away.
TEST(QualityControllerTest, StaysBelowWhenTheStepCannotPayTheStartFps) {
  QualityControllerConfig config;
  config.start_fps = 60;
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  config.fps_protected_resolution_confirm_ms = 0;
  QualityController controller(config);
  // 26000 usable, a 20800 budget: 1440p is above its threshold but 1440p
  // at 60 fps needs 24000. The stream holds 1080p@60 (1080p@60 needs 9000).
  controller.Update(26000, 0, Timestamp::Millis(0));
  controller.Update(26000, 0, Timestamp::Millis(200));
  controller.Update(26000, 0, Timestamp::Millis(400));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_EQ(controller.target().fps, 60);
  EXPECT_EQ(controller.bandwidth_limited(), true);
  // A real famine prices the resolution first while the framerate is
  // above the protected floor: 6000 usable is a 4800 budget, under the
  // 1080p@60 margin (7200) - the fps protection gives up the 1080p rung
  // and keeps the 60.
  controller.Update(6000, 0, Timestamp::Millis(1000));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.target().fps, 60);
  ASSERT_FALSE(controller.changes().empty());
  EXPECT_EQ(controller.changes().back().reason,
            QualityChangeReason::kFpsProtection);
  // With the resolution at its floor, the next famine update takes the
  // framerate: a deeper famine (4000 usable is a 3200 budget, under the
  // 720p@60 margin of 4800 - the 6000 usable one converges to 4800 from
  // above and never crosses) sheds the rung.
  controller.Update(4000, 0, Timestamp::Millis(2000));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.target().fps, 50);
}

// Every rung the ladder gives up or climbs is recorded with the budget
// that decided it: a downgrade is invisible on the wire, so the report
// carries the reason.
// A probe swing that pushes the budget under the rung's margin for less
// than the down dwell must not start an encoder restart: the bitrate
// follows the budget immediately, the rung only goes when the famine
// outlasts the swing.
TEST(QualityControllerTest, FpsDownStepWaitsForTheDownDwell) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  // Settle at 1080p@60: 11250 usable, a 9000 budget, exactly the
  // 1080p@60 need (and below the 1440p threshold, so no step up waits).
  controller.Update(11250, 0, Timestamp::Millis(0));
  controller.Update(11250, 0, Timestamp::Millis(100));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_EQ(controller.target().fps, 60);
  // A dip under the fps margin but above the 1080p rung's own margin
  // (3600) - a probe swing the resolution survives - whose filtered
  // budget stays under the margin for less than the 250 ms dwell: no rung
  // moves. (The budget is the ~200 ms filtered one; a 40 ms dip at 6000
  // usable keeps the filter under 7200 for about 150 ms.)
  controller.Update(6000, 0, Timestamp::Millis(200));
  controller.Update(6000, 0, Timestamp::Millis(240));
  controller.Update(11250, 0, Timestamp::Millis(300));
  controller.Update(11250, 0, Timestamp::Millis(400));
  EXPECT_EQ(controller.target().fps, 60);
  // A famine that outlasts the dwell starts the confirms: at 1651 the
  // dwell (250 ms) is outlived but neither the fps confirm (dwell + 500)
  // nor the fps protection's own longer one has run, so no rung moves.
  controller.Update(6000, 0, Timestamp::Millis(1400));
  controller.Update(6000, 0, Timestamp::Millis(1450));
  controller.Update(6000, 0, Timestamp::Millis(1651));
  EXPECT_EQ(controller.target().fps, 60);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  controller.Update(6000, 0, Timestamp::Millis(2000));
  EXPECT_EQ(controller.target().fps, 60)
      << "the fps confirm is dwell + 500, which ends at 2150";
  // At 3450 the fps protection's confirm (dwell + 1750) is outlived: the
  // 1080p rung goes, the 60 stays.
  controller.Update(6000, 0, Timestamp::Millis(3450));
  ASSERT_EQ(controller.changes().size(), 1u);
  EXPECT_EQ(controller.changes().back().from, VideoResolution::k1080p);
  EXPECT_EQ(controller.changes().back().to, VideoResolution::k720p);
  EXPECT_EQ(controller.changes().back().reason,
            QualityChangeReason::kFpsProtection);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.target().fps, 60);
}

TEST(QualityControllerTest, FpsChangesAreRecorded) {
  QualityControllerConfig config;
  config.start_fps = 60;
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  config.fps_protected_resolution_confirm_ms = 0;
  config.fps_up_window_ms = 200;
  config.fps_up_confirm_windows = 1;
  QualityController controller(config);
  // Walk down: 3750 usable is the 720p@30 budget, from a 60 fps start.
  controller.Update(3750, 0, Timestamp::Millis(0));
  controller.Update(3750, 0, Timestamp::Millis(100));
  controller.Update(3750, 0, Timestamp::Millis(200));
  EXPECT_EQ(controller.target().fps, 30);
  ASSERT_FALSE(controller.fps_changes().empty());
  for (const FpsChange& change : controller.fps_changes()) {
    EXPECT_LT(change.to, change.from);
    EXPECT_EQ(change.budget_kbps, 3000);
    // Every recorded rung carries the numbers the decision compared.
    EXPECT_EQ(change.need_kbps, FpsNeedKbps(VideoResolution::k720p,
                                            change.from));
    EXPECT_EQ(change.overhead_kbps, 0);
    EXPECT_EQ(change.reason, FpsChangeReason::kFamine);
  }
  const size_t down_count = controller.fps_changes().size();
  // Walk back up, one rung per filled surplus window: 9000 usable is a
  // 7200 budget, over 1.1x of the 720p@60 need (6600).
  controller.Update(9000, 0, Timestamp::Millis(5000));
  controller.Update(9000, 0, Timestamp::Millis(5200));
  controller.Update(9000, 0, Timestamp::Millis(5400));
  controller.Update(9000, 0, Timestamp::Millis(5600));
  controller.Update(9000, 0, Timestamp::Millis(5800));
  controller.Update(9000, 0, Timestamp::Millis(6000));
  EXPECT_EQ(controller.target().fps, 60);
  ASSERT_GT(controller.fps_changes().size(), down_count);
  for (size_t i = down_count; i < controller.fps_changes().size(); ++i) {
    EXPECT_GT(controller.fps_changes()[i].to,
              controller.fps_changes()[i].from);
    EXPECT_LE(controller.fps_changes()[i].to, 60);
    EXPECT_EQ(controller.fps_changes()[i].reason, FpsChangeReason::kSurplus);
    EXPECT_EQ(controller.fps_changes()[i].need_kbps,
              FpsNeedKbps(VideoResolution::k720p,
                          controller.fps_changes()[i].to));
  }
}

// The climb needs three consecutive 500 ms windows of surplus: 1.5 s of
// it moves one rung, anything shorter moves nothing - an estimate swing
// across the rung's need lasts well under a second, and every swing
// bought climb used to be paid back on the way down.
TEST(QualityControllerTest, FpsUpStepNeedsConsecutiveSurplusWindows) {
  QualityControllerConfig config;
  config.start_fps = 60;
  // Off so the famine below walks the framerate, not the resolution.
  config.fps_hold_floor = 0;
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  QualityController controller(config);
  // Settle at 1080p@50: 8000 usable is a 6400 budget, under the 60 rung's
  // margin (7200) but above the 50 rung's (4000).
  controller.Update(8000, 0, Timestamp::Millis(0));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_EQ(controller.target().fps, 50);

  // Surplus from here on: 14000 usable is a 11200 budget, over 1.1x of
  // the 60 rung's need (9900). 1400 ms of it fills two windows and part
  // of the third - no rung.
  for (int64_t t = 1000; t <= 2400; t += 100) {
    controller.Update(14000, 0, Timestamp::Millis(t));
    ASSERT_EQ(controller.target().fps, 50) << "t=" << t;
  }
  // The third window fills at 2500: one rung.
  controller.Update(14000, 0, Timestamp::Millis(2500));
  EXPECT_EQ(controller.target().fps, 60);
  ASSERT_EQ(controller.fps_changes().size(), 2u);  // the settle + the climb
  EXPECT_EQ(controller.fps_changes().back().reason, FpsChangeReason::kSurplus);
  EXPECT_GT(controller.fps_changes().back().budget_kbps, 0);
  EXPECT_EQ(controller.fps_changes().back().need_kbps,
            FpsNeedKbps(VideoResolution::k1080p, 60));
}

// One update without the surplus restarts the count from zero: the rung
// waits for three whole windows again.
TEST(QualityControllerTest, FpsUpWindowsRestartOnADip) {
  QualityControllerConfig config;
  config.start_fps = 60;
  config.fps_hold_floor = 0;
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  QualityController controller(config);
  controller.Update(8000, 0, Timestamp::Millis(0));
  EXPECT_EQ(controller.target().fps, 50);

  // 900 ms of surplus (two windows' worth and a bit), then one dip.
  for (int64_t t = 1000; t <= 1900; t += 100) {
    controller.Update(14000, 0, Timestamp::Millis(t));
  }
  controller.Update(8000, 0, Timestamp::Millis(2000));
  EXPECT_EQ(controller.target().fps, 50);
  // Surplus again from 2100: the full 1500 ms is owed from scratch.
  for (int64_t t = 2100; t <= 3500; t += 100) {
    controller.Update(14000, 0, Timestamp::Millis(t));
    ASSERT_EQ(controller.target().fps, 50) << "t=" << t;
  }
  controller.Update(14000, 0, Timestamp::Millis(3600));
  EXPECT_EQ(controller.target().fps, 60);
}

// A budget at the rung's need but under the surplus margin never climbs:
// the margin is what the windows are asked for.
TEST(QualityControllerTest, FpsUpStepNeedsTheSurplusMargin) {
  QualityControllerConfig config;
  config.start_fps = 60;
  config.fps_hold_floor = 0;
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  QualityController controller(config);
  controller.Update(8000, 0, Timestamp::Millis(0));
  EXPECT_EQ(controller.target().fps, 50);

  // 11250 usable is a 9000 budget - exactly the 1080p@60 need, under the
  // 1.1x margin. Three seconds of it move nothing beyond the settle rung
  // the test started with.
  for (int64_t t = 1000; t <= 4000; t += 200) {
    controller.Update(11250, 0, Timestamp::Millis(t));
    ASSERT_EQ(controller.target().fps, 50) << "t=" << t;
  }
  ASSERT_EQ(controller.fps_changes().size(), 1u);
  EXPECT_EQ(controller.fps_changes()[0].reason, FpsChangeReason::kFamine);
}

// The confirm on top of the dwell: the first rung of a famine waits
// dwell + confirm (750 ms here), the next ones only the dwell - the
// famine is latched until the budget holds above the margin again.
TEST(QualityControllerTest, FpsDownStepWaitsForTheConfirm) {
  QualityControllerConfig config;
  config.start_fps = 60;
  config.fps_hold_floor = 0;
  QualityController controller(config);
  // Settle at 1080p@60: 11250 usable is a 9000 budget, exactly the rung's
  // need and above its margin.
  controller.Update(11250, 0, Timestamp::Millis(0));
  controller.Update(11250, 0, Timestamp::Millis(200));
  EXPECT_EQ(controller.target().fps, 60);

  // The famine starts at 1000: the first rung goes at 1750 (750 ms of
  // famine), the second 250 ms later (latched). 5000 usable keeps the
  // filter above the resolution's own margin, so only fps rungs move.
  controller.Update(5000, 0, Timestamp::Millis(1000));
  controller.Update(5000, 0, Timestamp::Millis(1749));
  EXPECT_EQ(controller.target().fps, 60);
  controller.Update(5000, 0, Timestamp::Millis(1750));
  EXPECT_EQ(controller.target().fps, 50);
  ASSERT_EQ(controller.fps_changes().size(), 1u);
  EXPECT_EQ(controller.fps_changes().back().reason, FpsChangeReason::kFamine);
  EXPECT_GT(controller.fps_changes().back().budget_kbps, 0);
  EXPECT_EQ(controller.fps_changes().back().need_kbps,
            FpsNeedKbps(VideoResolution::k1080p, 60));
  controller.Update(5000, 0, Timestamp::Millis(1999));
  EXPECT_EQ(controller.target().fps, 50);
  controller.Update(5000, 0, Timestamp::Millis(2000));
  EXPECT_EQ(controller.target().fps, 40);
  EXPECT_EQ(controller.fps_changes().back().reason, FpsChangeReason::kFamine);
}

// Before the media flows the usable bandwidth is not a measurement: the
// fps ladder holds its rung and its timers, however long the zeros last.
TEST(QualityControllerTest, FpsLadderHoldsUntilMediaIsReady) {
  QualityControllerConfig config;
  config.start_fps = 60;
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  config.fps_protected_resolution_confirm_ms = 0;
  QualityController controller(config);
  for (int64_t t = 0; t <= 3000; t += 500) {
    controller.Update(1000, 0, Timestamp::Millis(t), std::nullopt,
                      /*fps_ladder_ready=*/false);
    EXPECT_EQ(controller.target().fps, 60) << "t=" << t;
    EXPECT_TRUE(controller.fps_changes().empty()) << "t=" << t;
  }
  // The resolution ladder still ran (its evidence is the resolution
  // margin, which a zero budget is under); the first ready update moves
  // the framerate, one rung.
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  controller.Update(1000, 0, Timestamp::Millis(3500), std::nullopt,
                    /*fps_ladder_ready=*/true);
  EXPECT_EQ(controller.target().fps, 50);
  ASSERT_EQ(controller.fps_changes().size(), 1u);
}

// The fps protection's evidence trail: a famine above the floor gives up
// resolution rungs, and each is recorded with its reason - the budget
// down step from the resolution's own margin, the protection step, and
// the famine step the framerate finally pays with.
TEST(QualityControllerTest, FpsChangeCarriesItsEvidence) {
  QualityControllerConfig config;
  config.start_fps = 60;
  config.fps_hold_floor = 0;
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  QualityController controller(config);
  // A famine priced with overhead: 5000 usable minus 1000 of parity and
  // retransmission is a 3200 budget. The first update drops the
  // resolution to its floor and sheds a rung; the rung's record carries
  // the budget it read, the need it gave up and the overhead the budget
  // was priced against.
  controller.Update(5000, 1000, Timestamp::Millis(0));
  ASSERT_EQ(controller.fps_changes().size(), 1u);
  const FpsChange& famine = controller.fps_changes()[0];
  EXPECT_EQ(famine.reason, FpsChangeReason::kFamine);
  EXPECT_EQ(famine.budget_kbps, 3200);
  EXPECT_EQ(famine.need_kbps, FpsNeedKbps(VideoResolution::k720p, 60));
  EXPECT_EQ(famine.overhead_kbps, 1000);

  // A collapse: climb to 1440p on a rich budget, then crash so deep that
  // the fps rung goes under the resolution's own margin in the same
  // update the resolution shed (1440p -> 1080p): the fps record says
  // kCollapse.
  for (int64_t t = 500; t <= 1000; t += 100) {
    controller.Update(40000, 0, Timestamp::Millis(t));
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  controller.Update(2000, 0, Timestamp::Millis(2000));
  ASSERT_GE(controller.fps_changes().size(), 2u);
  EXPECT_EQ(controller.fps_changes().back().reason,
            FpsChangeReason::kCollapse);
  EXPECT_GT(controller.fps_changes().back().budget_kbps, 0);
  EXPECT_EQ(controller.changes().back().reason,
            QualityChangeReason::kBudgetDown);

  // And a surplus: recover, hold the windows, climb - the record names
  // the rung taken.
  for (int64_t t = 3000; t <= 5000; t += 100) {
    controller.Update(40000, 0, Timestamp::Millis(t));
  }
  ASSERT_GE(controller.fps_changes().size(), 3u);
  const FpsChange& climb = controller.fps_changes().back();
  EXPECT_EQ(climb.reason, FpsChangeReason::kSurplus);
  EXPECT_GT(climb.to, climb.from);
  EXPECT_GT(climb.need_kbps, 0);
}

// The order the product gives way above the floor: famine at 1440p@60
// first gives up resolution rungs (one confirm each), the framerate
// stays at 60 until the resolution is at its floor.
TEST(QualityControllerTest, FamineGivesUpResolutionBeforeTheProtectedFramerate) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  // Climb to 1440p: 40000 usable is a 32000 budget, over the 1440p@60
  // need (24000).
  controller.Update(40000, 0, Timestamp::Millis(0));
  controller.Update(40000, 0, Timestamp::Millis(200));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_EQ(controller.target().fps, 60);
  ASSERT_EQ(controller.changes().size(), 1u);
  EXPECT_EQ(controller.changes()[0].reason, QualityChangeReason::kBudgetUp);

  // Famine from 1000 on, fed every 100 ms so the confirms run on the
  // design timings: 5000 usable is a 4000 budget - under the 1440p
  // resolution margin, so the resolution sheds to 1080p at once (its own
  // immediate rule), but above the 1080p one, so nothing fires twice.
  controller.Update(5000, 0, Timestamp::Millis(1000));
  ASSERT_EQ(controller.changes().size(), 2u);
  EXPECT_EQ(controller.changes()[1].from, VideoResolution::k1440p);
  EXPECT_EQ(controller.changes()[1].to, VideoResolution::k1080p);
  EXPECT_EQ(controller.changes()[1].reason, QualityChangeReason::kBudgetDown);
  for (int64_t t = 1100; t <= 3000; t += 100) {
    controller.Update(5000, 0, Timestamp::Millis(t));
    ASSERT_EQ(controller.target().fps, 60) << "t=" << t;
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p)
        << "t=" << t;
  }
  // The fps protection's confirm (dwell 250 + 1750, from the famine
  // start at 1000) is out at 3100: the 1080p rung goes, the 60 keeps.
  controller.Update(5000, 0, Timestamp::Millis(3100));
  ASSERT_EQ(controller.changes().size(), 3u);
  EXPECT_EQ(controller.changes()[2].from, VideoResolution::k1080p);
  EXPECT_EQ(controller.changes()[2].to, VideoResolution::k720p);
  EXPECT_EQ(controller.changes()[2].reason,
            QualityChangeReason::kFpsProtection);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.target().fps, 60);
  // At the floor resolution the latched famine finally takes the
  // framerate, the next update.
  controller.Update(5000, 0, Timestamp::Millis(3200));
  EXPECT_EQ(controller.target().fps, 50);
  ASSERT_EQ(controller.fps_changes().size(), 1u);
  EXPECT_EQ(controller.fps_changes()[0].reason, FpsChangeReason::kFamine);
  EXPECT_GT(controller.fps_changes()[0].budget_kbps, 0);
  EXPECT_GT(controller.fps_changes()[0].need_kbps, 0);
}

// The rung the protection gave up stays unclimbed for the reclaim hold:
// the swing that follows the famine would otherwise price it straight
// back into the next one.
TEST(QualityControllerTest, ProtectedRungIsNotRetakenBeforeTheReclaimHold) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  controller.Update(40000, 0, Timestamp::Millis(0));
  controller.Update(40000, 0, Timestamp::Millis(200));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);

  // The famine of the previous test: the protection gives 1440p then
  // 1080p up (immediate rule, then the confirm) and holds the rung for
  // 10 s from 3100.
  controller.Update(5000, 0, Timestamp::Millis(1000));
  for (int64_t t = 1100; t <= 3000; t += 100) {
    controller.Update(5000, 0, Timestamp::Millis(t));
  }
  controller.Update(5000, 0, Timestamp::Millis(3100));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  controller.Update(5000, 0, Timestamp::Millis(3200));
  EXPECT_EQ(controller.target().fps, 50);

  // Rich again from 4000, fed every 100 ms: the framerate climbs back
  // after its own surplus windows, the resolution stays at its floor
  // until the hold ends at 13100.
  for (int64_t t = 4000; t <= 12000; t += 100) {
    controller.Update(40000, 0, Timestamp::Millis(t));
    ASSERT_EQ(controller.target().resolution, VideoResolution::k720p)
        << "t=" << t;
  }
  EXPECT_EQ(controller.target().fps, 60);
  // The hold is over at 13100; the ladder climbs one rung per dwell:
  // 1080p at 13300 and 1440p at 13500. The 4k step stays out of reach:
  // the transmitted peak of 40 Mbps prices the 4k@60 media budget at
  // 32000, under its 50000 need.
  controller.Update(40000, 0, Timestamp::Millis(13100));
  controller.Update(40000, 0, Timestamp::Millis(13300));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  controller.Update(40000, 0, Timestamp::Millis(13500));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
}

// The carried frame rate bar (M6-3): delivered evidence only ever steps
// the ladder down, one dwell to the first step and one settle per step
// after, through 1440p -> 1080p -> 720p and then the fps rungs.
TEST(QualityControllerTest, RealizedFrameRateOnlyEverStepsDown) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  // 50000 usable is a 40000 budget: it pays 1440p@60 (24000) and cannot
  // pay the 4k step at the transmitted peak (32000 < 50000), so the
  // ladder parks at 1440p.
  controller.Update(50000, 0, Timestamp::Millis(0), std::nullopt, true, 40);
  controller.Update(50000, 0, Timestamp::Millis(200), std::nullopt, true, 40);
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1440p);
  ASSERT_EQ(controller.target().fps, 60);

  // The wire only ever showed 40 fps. The climb to 1440p at 200 is a
  // rung move itself - its own encoder restart reads as a low rate, so
  // the carried bar settles until 2200 and its dwell starts at 2300.
  // The low rate was already held when the settle ended, so the first
  // step lands at 2200 (settle end), then one per settle (2000 ms):
  // 1440p, 1080p, 720p, fps 50, fps 40 - where the delivered 40 meets
  // the 40 rung's own bar (34) and the ladder stops.
  struct Step {
    int64_t at_ms;
    VideoResolution res;
    int fps;
  };
  const Step step_table[] = {{2200, VideoResolution::k1080p, 60},
                             {4200, VideoResolution::k720p, 60},
                             {6200, VideoResolution::k720p, 50},
                             {8200, VideoResolution::k720p, 40}};
  const std::vector<Step> pending(std::begin(step_table),
                                  std::end(step_table));
  Step current{0, VideoResolution::k1440p, 60};
  auto expected = pending;
  int64_t t = 200;
  while (t <= 8400) {
    t += 100;
    controller.Update(50000, 0, Timestamp::Millis(t), std::nullopt, true, 40);
    if (!expected.empty() && t >= expected.front().at_ms) {
      current = expected.front();
      expected.erase(expected.begin());
    }
    // At its step time and after, the rung the ladder is at - before it,
    // the rung it came from. Past the last step nothing moves either,
    // however rich the budget stays.
    EXPECT_EQ(controller.target().resolution, current.res) << "t=" << t;
    EXPECT_EQ(controller.target().fps, current.fps) << "t=" << t;
  }
  ASSERT_EQ(controller.changes().size(), 3u);
  EXPECT_EQ(controller.changes()[0].reason, QualityChangeReason::kBudgetUp);
  EXPECT_EQ(controller.changes()[1].reason, QualityChangeReason::kCarried);
  EXPECT_EQ(controller.changes()[2].reason, QualityChangeReason::kCarried);
  ASSERT_EQ(controller.fps_changes().size(), 2u);
  EXPECT_EQ(controller.fps_changes()[0].reason, FpsChangeReason::kCarried);
  EXPECT_EQ(controller.fps_changes()[1].reason, FpsChangeReason::kCarried);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.target().fps, 40);
}

TEST(QualityControllerTest, RealizedRateNeedsTheDwellAndTheSettle) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  // The warm-up delivers 60: the carried bar never arms, so the low
  // rate's dwell starts fresh when it begins.
  controller.Update(50000, 0, Timestamp::Millis(0), std::nullopt, true, 60);
  controller.Update(50000, 0, Timestamp::Millis(200), std::nullopt, true, 60);
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1440p);
  // The climb's own settle runs to 2200. 900 ms of low delivered rate
  // after it (2300..3200) is under the dwell: nothing moves.
  for (int64_t t = 2300; t <= 3200; t += 100) {
    controller.Update(50000, 0, Timestamp::Millis(t), std::nullopt, true, 40);
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1440p)
        << "t=" << t;
    ASSERT_EQ(controller.target().fps, 60) << "t=" << t;
  }
  // The dwell is out at 3300: the first step.
  controller.Update(50000, 0, Timestamp::Millis(3300), std::nullopt, true, 40);
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p);
  // The settle holds the bar off for 2000 ms: no second step inside it,
  // whatever the delivered rate reads.
  for (int64_t t = 3400; t <= 5200; t += 100) {
    controller.Update(50000, 0, Timestamp::Millis(t), std::nullopt, true, 40);
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p)
        << "t=" << t;
  }
  controller.Update(50000, 0, Timestamp::Millis(5300), std::nullopt, true, 40);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
}

TEST(QualityControllerTest, RealizedRateNeverBlocksAClimbAfterItsReclaim) {
  QualityControllerConfig config;
  config.start_fps = 60;
  // The rung backoff off: this pins the reclaim gate of the carried step
  // alone (the rung ban is `HealthOrCarriedDowngradeBarsTheRung`).
  config.rung_backoff_ms = 0;
  QualityController controller(config);
  controller.Update(50000, 0, Timestamp::Millis(0), std::nullopt, true, 60);
  controller.Update(50000, 0, Timestamp::Millis(200), std::nullopt, true, 60);
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1440p);
  // Low delivered 2300..3300 (dwell): the carried step at 3300,
  // 1440p -> 1080p, reclaim to 13300.
  for (int64_t t = 2300; t <= 3200; t += 100) {
    controller.Update(50000, 0, Timestamp::Millis(t), std::nullopt, true, 40);
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1440p)
        << "t=" << t;
  }
  controller.Update(50000, 0, Timestamp::Millis(3300), std::nullopt, true, 40);
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p);
  // The wire recovers; the rung still does not come back inside the
  // reclaim, however rich the budget.
  for (int64_t t = 3400; t <= 13400; t += 100) {
    controller.Update(50000, 0, Timestamp::Millis(t), std::nullopt, true, 60);
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p)
        << "t=" << t;
  }
  // The reclaim is over at 13300: one dwell later the climb runs.
  controller.Update(50000, 0, Timestamp::Millis(13600), std::nullopt, true, 60);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
}

// A rung a health downgrade gave up stays unclimbed 30 s; the next
// downgrade of the same rung doubles it to 60 s. The ban rides the same
// display-first switch as the protection, so a 30 fps session - the
// calibration world - is never barred.
TEST(QualityControllerTest, HealthOrCarriedDowngradeBarsTheRung) {
  const ReceiveHealthInput sick = [] {
    ReceiveHealthInput h;
    h.decode_ratio = 0.2;
    h.window_frames = 100;
    h.health_share = 1.0;
    return h;
  }();
  const ReceiveHealthInput healthy = [] {
    ReceiveHealthInput h;
    h.decode_ratio = 1.0;
    h.window_frames = 100;
    h.health_share = 1.0;
    return h;
  }();
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  controller.Update(40000, 0, Timestamp::Millis(0));
  controller.Update(40000, 0, Timestamp::Millis(200));
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1440p);
  // Health downgrade at 1500 (500 ms dwell): 1440p -> 1080p, strike 1.
  for (int64_t t = 1000; t <= 1500; t += 100) {
    controller.Update(40000, 0, Timestamp::Millis(t), sick);
  }
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p);
  // Healthy: the hold clears after the 8 s recovery dwell, and the
  // budget pays - but the rung is out until 31500 (strike 1: 30 s from
  // the downgrade at 1500).
  for (int64_t t = 1600; t <= 10000; t += 100) {
    controller.Update(40000, 0, Timestamp::Millis(t), healthy);
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p)
        << "t=" << t;
  }
  for (int64_t t = 10100; t <= 31400; t += 1000) {
    controller.Update(40000, 0, Timestamp::Millis(t), healthy);
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p)
        << "t=" << t;
  }
  controller.Update(40000, 0, Timestamp::Millis(31500), healthy);
  controller.Update(40000, 0, Timestamp::Millis(31700), healthy);
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
  // The second downgrade of the same rung doubles the ban: strike 2 is
  // 60 s from 31700 - out until 91700, however healthy the recovery.
  for (int64_t t = 31800; t <= 32300; t += 100) {
    controller.Update(40000, 0, Timestamp::Millis(t), sick);
  }
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p);
  for (int64_t t = 32400; t <= 42000; t += 1000) {
    controller.Update(40000, 0, Timestamp::Millis(t), healthy);
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p)
        << "t=" << t;
  }
  EXPECT_GT(controller.rung_backoff_remaining_ms(VideoResolution::k1440p,
                                                 Timestamp::Millis(42000)),
            0);
  EXPECT_EQ(controller.rung_backoff_remaining_ms(VideoResolution::k1080p,
                                                 Timestamp::Millis(42000)),
            0);
}

TEST(QualityControllerTest, CarriedChangeCarriesItsEvidence) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  controller.Update(50000, 0, Timestamp::Millis(0), std::nullopt, true);
  controller.Update(50000, 0, Timestamp::Millis(200), std::nullopt, true);
  for (int64_t t = 300; t <= 9100; t += 100) {
    controller.Update(50000, 0, Timestamp::Millis(t), std::nullopt, true, 40);
  }
  bool saw_carried_res = false;
  for (const QualityChange& change : controller.changes()) {
    if (change.reason == QualityChangeReason::kCarried) {
      saw_carried_res = true;
      EXPECT_GT(change.delivered_fps, 0);
      EXPECT_GT(change.budget_kbps, 0);
    } else {
      EXPECT_EQ(change.delivered_fps, -1);
    }
  }
  ASSERT_TRUE(saw_carried_res);
  bool saw_carried_fps = false;
  for (const FpsChange& change : controller.fps_changes()) {
    if (change.reason == FpsChangeReason::kCarried) {
      saw_carried_fps = true;
      EXPECT_GT(change.delivered_fps, 0);
      EXPECT_GT(change.budget_kbps, 0);
      EXPECT_GT(change.need_kbps, 0);
    } else {
      EXPECT_EQ(change.delivered_fps, -1);
    }
  }
  ASSERT_TRUE(saw_carried_fps);
}

TEST(QualityControllerTest, UnknownBudgetHoldsRungsAndTheFilter) {
  QualityControllerConfig config;
  config.start_fps = 60;
  QualityController controller(config);
  controller.Update(40000, 0, Timestamp::Millis(0));
  controller.Update(40000, 0, Timestamp::Millis(200));
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1440p);
  // A famine starts: 4000 budget is under the 1440p margin - the
  // resolution goes at once, the protection confirm starts.
  controller.Update(5000, 0, Timestamp::Millis(1000));
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p);
  for (int64_t t = 1100; t <= 2000; t += 100) {
    controller.Update(5000, 0, Timestamp::Millis(t));
  }

  // The path set blacks out: no budget evidence at all. The rung holds,
  // the filter keeps its value, the bitrate follows the raw budget to
  // the floor.
  controller.Update(0, 0, Timestamp::Millis(2100), std::nullopt, true, -1,
                    false);
  EXPECT_TRUE(controller.blackout_hold());
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  EXPECT_EQ(controller.target().fps, 60);
  EXPECT_NEAR(controller.filtered_budget_kbps(), 4000, 100);
  EXPECT_EQ(controller.target().bitrate_kbps, 0);

  // The paths are back: the famine timers start from zero, so the
  // protection's confirm is not out at its pre-blackout deadline (3000)
  // but a full dwell + confirm after the famine resumed (2200 + 250 +
  // 1750 = 4200).
  for (int64_t t = 2200; t <= 4100; t += 100) {
    controller.Update(5000, 0, Timestamp::Millis(t));
    ASSERT_FALSE(controller.blackout_hold()) << "t=" << t;
    ASSERT_EQ(controller.target().resolution, VideoResolution::k1080p)
        << "t=" << t;
    ASSERT_EQ(controller.target().fps, 60) << "t=" << t;
  }
  controller.Update(5000, 0, Timestamp::Millis(4250));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.changes().back().reason,
            QualityChangeReason::kFpsProtection);
}

// A session starting at or below the floor runs the old order: famine
// sheds framerate rungs directly, the protection never fires.
TEST(QualityControllerTest, FpsHoldFloorIsTheStartFramerateAtOrBelowFifty) {
  // At 50 the famine sheds a rung directly (budget 3700 is under the 50
  // rung's margin of 4000, above the resolution's own 3600 line), and at
  // 30 it sheds the resolution and the rung in the same update - either
  // way the protection never enters the story.
  struct Case {
    int start_fps;
    int usable;
  };
  const Case cases[] = {{50, 4625}, {30, 2500}};
  for (const Case& c : cases) {
    QualityControllerConfig config;
    config.start_fps = c.start_fps;
    config.fps_down_dwell_ms = 0;
    config.fps_down_confirm_ms = 0;
    QualityController controller(config);
    controller.Update(c.usable, 0, Timestamp::Millis(0));
    EXPECT_LT(controller.target().fps, c.start_fps) << "start " << c.start_fps;
    for (const QualityChange& change : controller.changes()) {
      EXPECT_NE(change.reason, QualityChangeReason::kFpsProtection);
    }
  }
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
  // The margin band is what this test exercises; the dwell and the
  // confirm have their own tests.
  config.fps_down_dwell_ms = 0;
  config.fps_down_confirm_ms = 0;
  config.fps_protected_resolution_confirm_ms = 0;
  config.fps_up_window_ms = 200;
  config.fps_up_confirm_windows = 1;
  QualityController controller(config);
  // Settle at 720p@30: 3750 of usable budget minus no overhead is 3000 of
  // media budget, exactly the 720p@30 need. The first update also drops
  // the resolution to its floor (3000 is far under the 1080p margin);
  // the rungs then come down from the 60 start one per update.
  controller.Update(3750, 0, Timestamp::Millis(0));
  EXPECT_EQ(controller.target().fps, 50);
  controller.Update(3750, 0, Timestamp::Millis(500));
  EXPECT_EQ(controller.target().fps, 40);
  controller.Update(3750, 0, Timestamp::Millis(1000));
  EXPECT_EQ(controller.target().resolution, VideoResolution::k720p);
  EXPECT_EQ(controller.target().fps, 30);
  // A probe dip into the margin band (2400..3000) gives the rung up for
  // nothing: the rung only goes below 80% of its need.
  controller.Update(3375, 0, Timestamp::Millis(1500));  // Budget 2700.
  controller.Update(3375, 0, Timestamp::Millis(1600));
  EXPECT_EQ(controller.target().fps, 30);
  // A famine below the margin (budget 2240 < 2400) takes the rung:
  // with the confirm at 0, the update that reads under the margin sheds
  // it.
  controller.Update(2800, 0, Timestamp::Millis(2000));
  EXPECT_EQ(controller.target().fps, 25);
  // And back up only once the surplus has held a window: 4400 usable is a
  // 3520 budget, over 1.1x of the 720p@30 need (3300). The filter has to
  // climb out of the famine first; the window that fills then takes the
  // rung, and 1.1x of the 720p@40 need (4400) is not reached, so 30
  // holds.
  controller.Update(4400, 0, Timestamp::Millis(2500));
  EXPECT_EQ(controller.target().fps, 25);
  controller.Update(4400, 0, Timestamp::Millis(2700));
  EXPECT_EQ(controller.target().fps, 30);
  controller.Update(4400, 0, Timestamp::Millis(3000));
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

// Two episodes of a 4k death. The budget that was on the wire when the
// picture died paid for 4k; once the budget itself has fallen under the 4k
// need, the bandwidth ladder is the gate that keeps the rung unclimbed, and
// the hold releases early instead of sitting out the full dwell. This is
// what keeps a startup collapse (a rich startup estimate that dies on the
// shared link it summed over) from pinning the ladder for 8 s.
TEST(QualityControllerTest, HealthHoldYieldsToABudgetThatExplainsIt) {
  QualityControllerConfig config;
  config.health_downgrade_dwell_ms = 500;
  QualityController controller(config);

  // Climb to 4k healthy, then let the picture die twice: 4k -> 1440p ->
  // 1080p, hold on, the lost rung of the episode is 4k.
  Timestamp now = Timestamp::Millis(0);
  for (int i = 0; i < 5; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  ASSERT_EQ(controller.target().resolution, VideoResolution::k4k);
  for (const VideoResolution expected :
       {VideoResolution::k1440p, VideoResolution::k1080p}) {
    for (int i = 0; i < 4; ++i) {
      controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
      now += TimeDelta::Millis(100);
    }
    now += TimeDelta::Millis(100);
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
    now += TimeDelta::Millis(100);
    ASSERT_EQ(controller.target().resolution, expected);
  }
  EXPECT_TRUE(controller.health_hold());

  // Healthy again, but the budget collapsed with the picture: 10000 of
  // usable is 8000 of media budget, far under the 25000 the 4k rung needs.
  // The hold releases after its short release dwell, not anywhere near
  // the 8 s.
  int ticks_to_release = 0;
  while (controller.health_hold() && ticks_to_release < 80) {
    controller.Update(10000, 0, now, HealthAt(1.0, 0, 1.0));
    ++ticks_to_release;
    now += TimeDelta::Millis(100);
  }
  ASSERT_FALSE(controller.health_hold()) << "hold never released";
  // First tick starts the count, the release dwell is 500 ms: six ticks.
  EXPECT_LE(ticks_to_release, 7) << "released late";
  EXPECT_LE(ticks_to_release * 100, 8000);

  // The budget cannot pay for what was lost, so the ladder stays where it
  // is: 8000 is 1080p room (4500), not 1440p room (12000), and no 4k.
  for (int i = 0; i < 10; ++i) {
    controller.Update(10000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
    EXPECT_EQ(controller.target().resolution, VideoResolution::k1080p);
  }
  // The wire widens again and the ladder climbs on its own dwell: the
  // hold is really gone, not merely quiet.
  for (int i = 0; i < 6; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k4k);
}

// The mirror case: the budget still pays for the rung the episode lost.
// Nothing has changed about the wire the rung died on, so the hold sits
// for the full recovery dwell - the early release must not loosen the
// protection exactly where it matters.
TEST(QualityControllerTest, HoldStaysWhileTheBudgetStillPaysTheLostRung) {
  QualityControllerConfig config;
  config.health_downgrade_dwell_ms = 500;
  QualityController controller(config);

  Timestamp now = Timestamp::Millis(0);
  for (int i = 0; i < 5; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  ASSERT_EQ(controller.target().resolution, VideoResolution::k4k);
  for (int i = 0; i < 4; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
    now += TimeDelta::Millis(100);
  }
  now += TimeDelta::Millis(100);
  controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
  now += TimeDelta::Millis(100);
  ASSERT_EQ(controller.target().resolution, VideoResolution::k1440p);
  EXPECT_TRUE(controller.health_hold());

  // Healthy again at the same rich budget (32000 of media budget against
  // the 25000 the lost 4k rung needs): the hold releases only when the
  // 8 s dwell completes - 80 ticks of health is 7.9 s, one short.
  for (int i = 0; i < 80; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    EXPECT_TRUE(controller.health_hold()) << "released early at "
                                          << now.ms();
    now += TimeDelta::Millis(100);
  }
  controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
  EXPECT_FALSE(controller.health_hold());
}

// The early release needs health AND budget continuously; either one
// failing for a tick restarts the count.
TEST(QualityControllerTest, ReleaseNeedsContinuousHealthAndBudget) {
  QualityControllerConfig config;
  config.health_downgrade_dwell_ms = 500;
  QualityController controller(config);

  Timestamp now = Timestamp::Millis(0);
  for (int i = 0; i < 5; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  ASSERT_EQ(controller.target().resolution, VideoResolution::k4k);
  for (const VideoResolution expected :
       {VideoResolution::k1440p, VideoResolution::k1080p}) {
    for (int i = 0; i < 4; ++i) {
      controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
      now += TimeDelta::Millis(100);
    }
    now += TimeDelta::Millis(100);
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
    now += TimeDelta::Millis(100);
    ASSERT_EQ(controller.target().resolution, expected);
  }
  EXPECT_TRUE(controller.health_hold());

  // Four clean ticks at the collapsed budget, then one sick tick: the
  // release count restarts, so the next four clean ticks must not release
  // (they only reach 400 ms of the 500).
  const auto clean = [&]() {
    controller.Update(10000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  };
  for (int i = 0; i < 4; ++i) {
    clean();
  }
  controller.Update(10000, 0, now, HealthAt(1.0, 0, 0.2));  // Sick.
  now += TimeDelta::Millis(100);
  for (int i = 0; i < 4; ++i) {
    clean();
    EXPECT_TRUE(controller.health_hold()) << "released after an "
                                             "interrupted run";
  }
  // The budget pays for the lost rung again: rich ticks push the filtered
  // budget over the 4k need (25000) within a few ticks, and while it pays,
  // the release count stays reset. A single rich tick cannot - the filter
  // gets there over ~3 ticks - so start this segment from a fresh count.
  controller.Update(10000, 0, now, HealthAt(1.0, 0, 0.2));  // Sick: resets.
  now += TimeDelta::Millis(100);
  for (int i = 0; i < 6 && controller.filtered_budget_kbps() < 25000; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  EXPECT_GE(controller.filtered_budget_kbps(), 25000);
  controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
  now += TimeDelta::Millis(100);
  for (int i = 0; i < 4; ++i) {
    clean();
    EXPECT_TRUE(controller.health_hold()) << "released while the budget "
                                             "paid for the lost rung";
  }
  // Continuous from here: the first clean tick is back under the need
  // (the filter answers within one tick) and starts the count; the six
  // clean ticks of this tail - the four above are part of the same count
  // - reach the 500 ms release dwell at the sixth.
  clean();
  EXPECT_TRUE(controller.health_hold()) << "released early at "
                                        << now.ms();
  clean();
  EXPECT_FALSE(controller.health_hold());
}

// The release prices the budget against the highest rung of the episode,
// not the one it landed on: a budget between the 1440p need and the 4k
// need releases the hold only because the rung it lost was 4k.
TEST(QualityControllerTest, LostRungIsTheTopOfTheEpisode) {
  QualityControllerConfig config;
  config.health_downgrade_dwell_ms = 500;
  QualityController controller(config);

  Timestamp now = Timestamp::Millis(0);
  for (int i = 0; i < 5; ++i) {
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  ASSERT_EQ(controller.target().resolution, VideoResolution::k4k);
  for (const VideoResolution expected :
       {VideoResolution::k1440p, VideoResolution::k1080p}) {
    for (int i = 0; i < 4; ++i) {
      controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
      now += TimeDelta::Millis(100);
    }
    now += TimeDelta::Millis(100);
    controller.Update(40000, 0, now, HealthAt(1.0, 0, 0.2));
    now += TimeDelta::Millis(100);
    ASSERT_EQ(controller.target().resolution, expected);
  }
  EXPECT_TRUE(controller.health_hold());

  // 16000 of media budget: under the 4k need (25000), over the 1440p need
  // (12000) and over the 1080p need (4500). The hold releases because the
  // episode's top rung was 4k - against the rung it landed on the budget
  // would pay and the hold would stay.
  int ticks_to_release = 0;
  while (controller.health_hold() && ticks_to_release < 80) {
    controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
    ++ticks_to_release;
    now += TimeDelta::Millis(100);
  }
  ASSERT_FALSE(controller.health_hold()) << "hold never released";
  EXPECT_LE(ticks_to_release, 7) << "released late";

  // The budget pays for 1440p: the ladder climbs there, on its own dwell,
  // and stops under the 4k the budget cannot pay for.
  for (int i = 0; i < 4; ++i) {
    controller.Update(20000, 0, now, HealthAt(1.0, 0, 1.0));
    now += TimeDelta::Millis(100);
  }
  EXPECT_EQ(controller.target().resolution, VideoResolution::k1440p);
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

// The dead gap watchdog: a released gap that RTX has not filled within the
// timeout asks for a key frame - once per gap, not while the frames behind
// it keep coming out with the same hole. A gap that fills in time never
// fires.
TEST(PathReassemblerTest, DeadGapAsksForAKeyFrame) {
  ReassemblerConfig config;
  config.frame_hold_ms = 60;
  config.dead_gap_timeout_ms = 300;
  ReassemblyRig rig(config);
  std::vector<std::pair<uint32_t, int64_t>> fired;
  rig.reassembler().set_dead_gap_callback(
      [&fired](uint32_t sequence, Timestamp now) {
        fired.emplace_back(sequence, now.ms());
      });

  // Frame 1 complete, so the release point starts ahead of the gap frame.
  {
    const uint32_t ts = 1000;
    rig.reassembler().OnMediaPacket(MakeRtpPacket(0, ts, false, 1200),
                                    Timestamp::Millis(800));
    rig.reassembler().OnMediaPacket(MakeRtpPacket(1, ts, false, 1200),
                                    Timestamp::Millis(801));
    rig.reassembler().OnMediaPacket(MakeRtpPacket(2, ts, true, 700),
                                    Timestamp::Millis(802));
  }

  // Frame 2: its middle packet is lost, no parity. The hold releases the
  // frame with a hole at 1061; the gap is sequence 4.
  const uint32_t ts2 = 4000;
  rig.reassembler().OnMediaPacket(MakeRtpPacket(3, ts2, false, 1200),
                                  Timestamp::Millis(1000));
  rig.reassembler().OnMediaPacket(MakeRtpPacket(5, ts2, true, 700),
                                  Timestamp::Millis(1002));
  rig.reassembler().Pump(Timestamp::Millis(1061));
  ASSERT_EQ(rig.reassembler().stats().frames_incomplete, 1u);
  EXPECT_EQ(rig.reassembler().stats().open_gaps, 1u);

  // A pump inside the timeout (the gap was released at 1061, the window
  // runs to 1361): nothing fires yet.
  rig.reassembler().Pump(Timestamp::Millis(1300));
  EXPECT_TRUE(fired.empty());

  // The timeout passes: one fire for the one gap, and it does not repeat -
  // not on the next pump, and not while the later frames keep coming out.
  rig.reassembler().Pump(Timestamp::Millis(1400));
  ASSERT_EQ(fired.size(), 1u);
  EXPECT_EQ(fired[0].first, 4u);
  EXPECT_EQ(fired[0].second, 1400);
  rig.reassembler().Pump(Timestamp::Millis(1500));
  EXPECT_EQ(fired.size(), 1u);
  EXPECT_EQ(rig.reassembler().stats().dead_gaps, 1u);

  // RTX fills the (already fired) hole inside a later gap's window: a
  // second gap that fills in time never fires.
  const uint32_t ts3 = 7000;
  rig.reassembler().OnMediaPacket(MakeRtpPacket(6, ts3, false, 1200),
                                  Timestamp::Millis(3000));
  rig.reassembler().OnMediaPacket(MakeRtpPacket(8, ts3, true, 700),
                                  Timestamp::Millis(3002));
  rig.reassembler().Pump(Timestamp::Millis(3061));  // Releases with a gap (7).
  EXPECT_EQ(rig.reassembler().stats().open_gaps, 1u);
  rig.reassembler().OnRtxFilled(7);
  EXPECT_EQ(rig.reassembler().stats().open_gaps, 0u);
  rig.reassembler().Pump(Timestamp::Millis(3500));
  EXPECT_EQ(fired.size(), 1u);

  // A very late original of a dead gap closes it the same way.
  const uint32_t ts4 = 10000;
  rig.reassembler().OnMediaPacket(MakeRtpPacket(9, ts4, false, 1200),
                                  Timestamp::Millis(4000));
  rig.reassembler().OnMediaPacket(MakeRtpPacket(11, ts4, true, 700),
                                  Timestamp::Millis(4002));
  rig.reassembler().Pump(Timestamp::Millis(4061));  // Releases with a gap (10).
  EXPECT_EQ(rig.reassembler().stats().open_gaps, 1u);
  rig.reassembler().OnMediaPacket(MakeRtpPacket(10, ts4, false, 1200),
                                  Timestamp::Millis(4100));
  EXPECT_EQ(rig.reassembler().stats().open_gaps, 0u);
  EXPECT_EQ(fired.size(), 1u);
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
  // No quota is in play here: the counters stay at zero.
  EXPECT_EQ(stats.quota_dropped_packets, 0u);
  EXPECT_EQ(stats.quota_overage_bytes, 0u);
}

// ---------------------------------------------------------------------------
// Control plane: quota clamp, probe exemption, leases, pool, usage
// ---------------------------------------------------------------------------

// Records what the controller asks the session to send.
class RecordingSink : public PathController::Sink {
 public:
  void SendHandshake(const std::string& path_id,
                     uint8_t /*step*/,
                     uint8_t /*total_steps*/) override {
    handshake_counts_[path_id]++;
  }
  int handshakes(const std::string& path_id) const {
    const auto it = handshake_counts_.find(path_id);
    return it == handshake_counts_.end() ? 0 : it->second;
  }

 private:
  std::map<std::string, int> handshake_counts_;
};

// Drives a `PathController` with plain structs, no network: handshakes are
// acknowledged at once, round trip echoes come back at a fixed 40 ms and
// every probe step is answered with the bytes a link at least as fast as
// the step would deliver, which lands the capacity estimate at the step
// rate. Time only moves through `Advance`.
class ControllerHarness {
 public:
  explicit ControllerHarness(PathControllerConfig config)
      : config_(config),
        field_trials_(CreateTestFieldTrials()),
        controller_(config, &field_trials_, &sink_) {}

  PathController& controller() { return controller_; }
  RecordingSink& sink() { return sink_; }
  int64_t now_ms() const { return now_ms_; }

  void AddCandidate(const std::string& id,
                    bool is_direct = false,
                    int quota_kbps = 0) {
    path_ids_.push_back(id);
    controller_.AddCandidate(id, is_direct);
    if (quota_kbps > 0) {
      controller_.SetPathQuota(id, quota_kbps);
    }
  }

  void Start() { controller_.Start(Timestamp::Millis(now_ms_)); }

  // Completes the handshake of `id` at the current time.
  void CompleteHandshake(const std::string& id) {
    for (uint8_t step = 0; step < 4; ++step) {
      HandshakeMessage ack;
      ack.session_epoch_us = 1;
      ack.step = step;
      ack.total_steps = 4;
      controller_.OnHandshakeAck(id, ack, Timestamp::Millis(now_ms_));
    }
  }

  void Advance(int64_t until_ms) {
    while (now_ms_ < until_ms) {
      now_ms_ += 5;
      const Timestamp now = Timestamp::Millis(now_ms_);
      for (const std::string& id : path_ids_) {
        if (muted_.count(id) > 0) {
          continue;
        }
        // Round trip echoes at a fixed 40 ms.
        PingEchoMessage echo;
        echo.seq = ++echo_seq_;
        echo.send_time_us = (now_ms_ - 40) * 1000;
        echo.recv_time_us = now_ms_ * 1000;
        controller_.OnPingEcho(id, echo, now);
        ModelProbe(id, now);
        FeedReport(id);
        if (sent_kbps_ > 0) {
          controller_.OnSent(id,
                             static_cast<size_t>(sent_kbps_) * 125 * 5 / 1000,
                             now);
        }
        if (group_padding_kbps_ > 0) {
          for (const SchedulerPath& scheduled :
               controller_.SchedulerPaths(now)) {
            if (scheduled.id == id && scheduled.padding) {
              controller_.OnProbeSent(
                  id, static_cast<size_t>(group_padding_kbps_) * 125 * 5 / 1000,
                  now);
              break;
            }
          }
        }
      }
      controller_.FastTick(now);
      controller_.Tick(now);
    }
  }

  // Data-sent accounting fed on every tick, kbps per path: what the
  // shared overload check reads as the group's push. 0 (the default)
  // feeds nothing, which keeps every other test's behavior untouched.
  int sent_kbps_ = 0;

  // Probe padding fed on every tick a group probe has a member's padding
  // flag on, kbps per padding path: what the scheduler would emit for the
  // step. 0 (the default) feeds none, which makes every group probe
  // inconclusive - the pre-M8 behavior the inconclusive-restores tests
  // pin.
  int group_padding_kbps_ = 0;

  // Brings `id` from a candidate to an active path at the capacity its
  // connect probe measured. The activation time sits between the end of
  // the connect probe and the first growth probe slot, so the path is
  // active and quiet at the end of it.
  void BringUp(const std::string& id) {
    AddCandidate(id);
    Start();
    CompleteHandshake(id);
    Advance(300);
  }

  PathSnapshot SnapshotOf(const std::string& id) {
    for (const PathSnapshot& snapshot : controller_.Snapshots()) {
      if (snapshot.id == id) {
        return snapshot;
      }
    }
    RTC_DCHECK_NOTREACHED();
    return PathSnapshot();
  }

  // Media rate the reports acknowledge, kbps, and the loss they report.
  int data_kbps_ = 2400;
  double loss_ratio_ = 0.0;

  // Path ids whose feedback the harness stops feeding - no echo, no
  // report, no sent accounting. This is how a path goes silent on the
  // controller, which is what a feedback-lost eviction and a blackout of
  // the whole set are made of.
  std::set<std::string> muted_;

 private:
  struct ProbeFeed {
    uint64_t bytes = 0;      // Cumulative probe bytes "received".
    uint64_t emitted = 0;    // Probe bytes "sent" on the step so far.
    Timestamp step_start = Timestamp::MinusInfinity();
    int64_t step_emit_until_ms = -1;
    uint64_t step_base = 0;
    uint64_t step_bytes = 0;  // Bytes the current step delivers.
    int rate_kbps = -1;
    int step_index = -1;
    bool was_probing = false;
  };

  ProbeStep StepOf(const ProbeFeed& feed) const {
    return feed.step_index < static_cast<int>(
                                 config_.connect_probe_steps.size())
               ? config_.connect_probe_steps[feed.step_index]
               : ProbeStep{0, config_.probe_duration_ms};
  }

  // What the scheduler and the wire do with a running probe step. The
  // scheduler emits the step at its rate for its duration - `OnProbeSent`
  // records the emission, which is what makes a step's verdict conclusive -
  // and a link at least as fast as the step delivers the burst inside the
  // step's own duration, which is the window the verdict reads. A delivered
  // step therefore lands the capacity estimate at 0.97x the step rate, the
  // growth the verdict applies.
  void ModelProbe(const std::string& id, Timestamp now) {
    ProbeFeed& feed = feeds_[id];
    const PathSnapshot snapshot = SnapshotOf(id);
    if (!snapshot.probing) {
      feed.was_probing = false;
      return;
    }
    const bool fresh_step =
        !feed.was_probing ||
        (snapshot.rate_kbps != feed.rate_kbps &&
         now.ms() >= feed.step_emit_until_ms);
    if (fresh_step) {
      feed.step_start = now;
      feed.step_base = feed.bytes;
      feed.emitted = 0;
      ++feed.step_index;
      const ProbeStep step = StepOf(feed);
      feed.step_emit_until_ms = now.ms() + step.duration_ms;
      feed.step_bytes = static_cast<uint64_t>(snapshot.rate_kbps) * 125 *
                        static_cast<uint64_t>(step.duration_ms) / 1000;
      feed.rate_kbps = snapshot.rate_kbps;
    }
    feed.was_probing = true;
    const ProbeStep step = StepOf(feed);
    if (now.ms() <= feed.step_emit_until_ms) {
      const uint64_t delta =
          static_cast<uint64_t>(snapshot.rate_kbps) * 125 * 5 / 1000;
      controller_.OnProbeSent(id, delta, now);
      feed.emitted += delta;
    }
    const int64_t since = (now - feed.step_start).ms() - 40;
    // The rise completes a little before the verdict window ends, so
    // the few ms between the real probe start and the first feed tick
    // cannot dilute the verdict.
    const double t =
        std::clamp(static_cast<double>(since) /
                       std::max(1, step.duration_ms - 10),
                   0.0, 1.0);
    feed.bytes = feed.step_base + static_cast<uint64_t>(feed.step_bytes * t);
  }

  // Feeds a receive report of `id`: a steady media rate, the configured
  // loss and the probe bytes integrated so far. `received_bytes` counts
  // everything the path delivered - probe padding included, the same
  // accounting the session keeps (`rx_bytes` vs `rx_probe_bytes`) - so a
  // read that excludes the probes can subtract one from the other.
  void FeedReport(const std::string& id) {
    data_bytes_ += static_cast<uint64_t>(data_kbps_) * 125 * 5 / 1000;
    expected_ += 20;
    received_ += static_cast<uint64_t>(20 * (1.0 - loss_ratio_));
    PathReportMessage report;
    report.first_seq = 1;
    report.expected = expected_;
    report.received = received_;
    report.received_bytes = data_bytes_ + feeds_[id].bytes;
    report.probe_bytes = feeds_[id].bytes;
    report.report_time_us = static_cast<uint64_t>(now_ms_) * 1000;
    controller_.OnReport(id, report, Timestamp::Millis(now_ms_));
  }

  PathControllerConfig config_;
  FieldTrials field_trials_;
  RecordingSink sink_;
  PathController controller_;
  int64_t now_ms_ = 0;
  int echo_seq_ = 0;
  uint64_t data_bytes_ = 0;
  uint64_t expected_ = 0;
  uint64_t received_ = 0;
  std::vector<std::string> path_ids_;
  std::map<std::string, ProbeFeed> feeds_;
};

// The scheduler counters price the media budget's overhead (parity +
// retransmissions + the control allowance). Two properties matter: a
// same millisecond second sample has a zero span and must not divide by
// it (the old per tick code produced inf, and after the int truncation
// a wrapped ~1e9 kbps that threw the encoder target to 300 kbps for a
// second), and a parity burst must reach the rate as a window average,
// not as a per tick spike.
TEST(PathControllerEstimateTest, CounterRatesIgnoreSameMillisecondTicks) {
  ControllerHarness h(PathControllerConfig{});
  // Steady 10 Mbps of parity, one 25 ms counter sample at a time: the
  // priced overhead settles at the parity rate plus the fixed 200 kbps
  // control allowance.
  uint64_t parity_total = 0;
  for (int i = 0; i < 24; ++i) {
    h.Advance(h.now_ms() + 25);
    parity_total += 31250;
    h.controller().OnSchedulerCounters(
        0, parity_total, 0, 0, Timestamp::Millis(h.now_ms()));
  }
  h.Advance(h.now_ms() + 25);
  EXPECT_NEAR(h.controller().PricedOverheadKbps(), 10200, 300);
  // The same millisecond again, carrying a 300 KB parity burst. Zero
  // span: no new rate, and the window average (which now contains the
  // burst) stays bounded.
  parity_total += 300 * 1024;
  h.controller().OnSchedulerCounters(
      0, parity_total, 0, 0, Timestamp::Millis(h.now_ms()));
  h.Advance(h.now_ms() + 25);
  const int priced = h.controller().PricedOverheadKbps();
  EXPECT_GE(priced, 8000);
  EXPECT_LE(priced, 20000);
}

TEST(PathControllerEstimateTest, CounterRateIsTheWindowAverage) {
  ControllerHarness h(PathControllerConfig{});
  uint64_t parity_total = 0;
  auto feed = [&h, &parity_total](uint64_t extra) {
    parity_total += extra;
    h.controller().OnSchedulerCounters(
        0, parity_total, 0, 0, Timestamp::Millis(h.now_ms()));
  };
  for (int i = 0; i < 24; ++i) {
    h.Advance(h.now_ms() + 25);
    feed(31250);
  }
  h.Advance(h.now_ms() + 25);
  EXPECT_NEAR(h.controller().PricedOverheadKbps(), 10200, 300);
  // One 260 KB parity burst inside a single tick. The old per tick span
  // read it as ~84 Mbps; over the window it is ~3.5 Mbps of error for as
  // long as the burst stays inside the window.
  h.Advance(h.now_ms() + 25);
  feed(260 * 1024);
  h.Advance(h.now_ms() + 25);
  const int bursty = h.controller().PricedOverheadKbps();
  EXPECT_GT(bursty, 10200);
  EXPECT_LT(bursty, 10200 + 8000);
  // A window later the burst has left it: the reading is the steady rate
  // again, within the quantization of the 25 ms samples.
  for (int i = 0; i < 24; ++i) {
    h.Advance(h.now_ms() + 25);
    feed(31250);
  }
  h.Advance(h.now_ms() + 25);
  EXPECT_NEAR(h.controller().PricedOverheadKbps(), 10200, 1500);
}

TEST(PathControllerQuotaTest, QuotaCapsRateAndDrain) {
  ControllerHarness h(PathControllerConfig{});
  h.BringUp("a");
  const int measured = h.SnapshotOf("a").bandwidth_kbps;
  ASSERT_GE(measured, kMinPathBandwidthKbps);
  ASSERT_LE(measured, kMaxPathBandwidthKbps);
  EXPECT_FALSE(h.SnapshotOf("a").probing);
  // Without a quota the path is shaped at its estimate.
  EXPECT_EQ(h.SnapshotOf("a").rate_kbps, measured);

  // Half the measured capacity: the clamp is the single choke point that
  // feeds the shaping rate, the drain and the encoder target.
  const int quota = measured / 2;
  h.controller().SetPathQuota("a", quota);
  h.Advance(h.now_ms() + 100);
  const PathSnapshot snapshot = h.SnapshotOf("a");
  EXPECT_EQ(snapshot.quota_kbps, quota);
  EXPECT_TRUE(snapshot.quota_bound());
  EXPECT_EQ(snapshot.rate_kbps, quota)
      << "shaping rate did not follow the clamp";
  // The quota enters as usable bandwidth - it is not discounted again.
  EXPECT_EQ(h.controller().quality().target().usable_bandwidth_kbps, quota);
  // The encoder target is the ladder of the clamped drain, exactly what
  // the stateless policy decides for it (no second 0.8).
  EXPECT_EQ(h.controller().EncoderTargetKbps(),
            ChooseQualityForBandwidth(quota,
                                      PathControllerConfig{}
                                          .control_overhead_kbps)
                .bitrate_kbps);
  EXPECT_LE(h.controller().MediaRateCapKbps(), quota);
  // The scheduler sees the clamped rate, and the quota bound flag.
  const std::vector<SchedulerPath> scheduler_paths =
      h.controller().SchedulerPaths(Timestamp::Millis(h.now_ms()));
  ASSERT_EQ(scheduler_paths.size(), 1u);
  EXPECT_EQ(scheduler_paths[0].rate_kbps, quota);
  EXPECT_TRUE(scheduler_paths[0].quota_bound);
}

TEST(PathControllerQuotaTest, ZeroQuotaMeansUnlimited) {
  // T1-U2 / T1-U13: a path quota of 0 is the session's "unconfigured" -
  // the path runs exactly as it would without a control plane, at the
  // rate it measured, with the same encoder target and media cap.
  ControllerHarness control(PathControllerConfig{});
  control.BringUp("a");
  control.Advance(control.now_ms() + 500);

  ControllerHarness h(PathControllerConfig{});
  h.BringUp("a");
  h.controller().SetPathQuota("a", 0);
  h.Advance(h.now_ms() + 500);
  const PathSnapshot quota_zero = h.SnapshotOf("a");
  const PathSnapshot untouched = control.SnapshotOf("a");
  EXPECT_FALSE(quota_zero.quota_bound());
  EXPECT_EQ(quota_zero.rate_kbps, untouched.rate_kbps);
  EXPECT_EQ(quota_zero.bandwidth_kbps, untouched.bandwidth_kbps);
  EXPECT_EQ(h.controller().MediaRateCapKbps(),
            control.controller().MediaRateCapKbps());
  EXPECT_EQ(h.controller().EncoderTargetKbps(),
            control.controller().EncoderTargetKbps());
  EXPECT_EQ(h.controller().quality().target().usable_bandwidth_kbps,
            control.controller().quality().target().usable_bandwidth_kbps);
  // The scheduler still carries the path: media flows on it.
  const std::vector<SchedulerPath> scheduler_paths =
      h.controller().SchedulerPaths(Timestamp::Millis(h.now_ms()));
  ASSERT_EQ(scheduler_paths.size(), 1u);
  EXPECT_EQ(scheduler_paths[0].rate_kbps, untouched.rate_kbps);
  EXPECT_FALSE(scheduler_paths[0].quota_bound);
}

TEST(PathControllerQuotaTest, QuotaAboveCapacityLeavesThePathAlone) {
  ControllerHarness h(PathControllerConfig{});
  h.BringUp("a");
  const int measured = h.SnapshotOf("a").bandwidth_kbps;
  h.controller().SetPathQuota("a", 2 * kMaxPathBandwidthKbps);
  // Between the first growth probe's verdict and the second's start.
  h.Advance(h.now_ms() + 500);
  EXPECT_FALSE(h.SnapshotOf("a").quota_bound());
  EXPECT_FALSE(h.SnapshotOf("a").probing);
  EXPECT_EQ(h.SnapshotOf("a").bandwidth_kbps, measured);
  EXPECT_EQ(h.SnapshotOf("a").rate_kbps, measured);
  EXPECT_EQ(h.controller().quality().target().usable_bandwidth_kbps, measured);
}

TEST(PathControllerQuotaTest, ConnectProbeIgnoresQuota) {
  // A quota below the connect probe steps must not keep the path from
  // measuring what it carries: the probe is exempt, otherwise a leased
  // path could never learn its capacity.
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", /*is_direct=*/false, /*quota_kbps=*/4000);
  h.Start();
  h.CompleteHandshake("a");
  h.Advance(165);
  EXPECT_TRUE(h.SnapshotOf("a").probing)
      << "connect probe did not run on a quota bound path";
  h.Advance(500);
  const PathSnapshot snapshot = h.SnapshotOf("a");
  EXPECT_FALSE(snapshot.probing);
  EXPECT_EQ(snapshot.bandwidth_kbps, kMaxPathBandwidthKbps * 97 / 100)
      << "the probe stopped at the quota instead of measuring the link";
  EXPECT_EQ(snapshot.rate_kbps, 4000);
  EXPECT_TRUE(snapshot.quota_bound());
}

TEST(PathControllerQuotaTest, QuotaBoundPathDoesNotGrowthProbe) {
  // The control run: without a quota the active path looks for spare
  // capacity, which is exactly what a quota bound path must not do - its
  // probe steps are sized from the capacity estimate and would push
  // several times past the quota.
  ControllerHarness control(PathControllerConfig{});
  control.BringUp("a");
  bool control_probed = false;
  const int64_t control_end = control.now_ms() + 4000;
  while (control.now_ms() < control_end) {
    control.Advance(std::min(control_end, control.now_ms() + 200));
    if (control.SnapshotOf("a").probing) {
      control_probed = true;
    }
  }
  EXPECT_TRUE(control_probed) << "control run never growth probed";

  ControllerHarness h(PathControllerConfig{});
  h.BringUp("a");
  h.controller().SetPathQuota("a", 4000);
  const int64_t end = h.now_ms() + 4000;
  while (h.now_ms() < end) {
    h.Advance(std::min(end, h.now_ms() + 200));
    const bool after = h.SnapshotOf("a").probing;

    EXPECT_FALSE(after)
        << "growth probe ran on a quota bound path at " << h.now_ms();
  }
}

TEST(PathControllerQuotaTest, RetiredPathIsNeverSelected) {
  ControllerHarness h(PathControllerConfig{});
  h.BringUp("a");
  ASSERT_TRUE(h.SnapshotOf("a").active);
  h.controller().RetirePath("a", Timestamp::Millis(h.now_ms()));
  h.Advance(h.now_ms() + 2000);
  const PathSnapshot snapshot = h.SnapshotOf("a");
  EXPECT_TRUE(snapshot.retired);
  EXPECT_EQ(snapshot.phase, PathPhase::kRetired);
  EXPECT_FALSE(snapshot.active);
  EXPECT_EQ(snapshot.rate_kbps, 0);
  EXPECT_EQ(snapshot.quota_kbps, 0);
  // Not in the scheduler paths: no shaping slot, no control traffic.
  bool in_scheduler_paths = false;
  for (const SchedulerPath& path :
       h.controller().SchedulerPaths(Timestamp::Millis(h.now_ms()))) {
    if (path.id == "a") {
      in_scheduler_paths = true;
    }
  }
  EXPECT_FALSE(in_scheduler_paths);
}

TEST(PathControllerQuotaTest, RetiredPathStopsHandshakeChatter) {
  // A failed path retries its handshake every `failed_retry_ms`. A
  // retired path is silent: its lease is gone, so the retries would only
  // be chatter on a link nobody pays for.
  PathControllerConfig config;
  ControllerHarness h(config);
  h.AddCandidate("a");
  h.Start();
  h.Advance(600);  // No answer: the handshake keeps retrying.
  ASSERT_GT(h.sink().handshakes("a"), 0);

  h.controller().RetirePath("a", Timestamp::Millis(h.now_ms()));
  const int handshakes_at_retire = h.sink().handshakes("a");
  h.Advance(h.now_ms() + 3 * config.failed_retry_ms + 100);
  EXPECT_EQ(h.sink().handshakes("a"), handshakes_at_retire)
      << "a retired path kept handshaking";

  // The control run without the retire: the retries continue.
  ControllerHarness control(config);
  control.AddCandidate("a");
  control.Start();
  control.Advance(600);
  const int control_handshakes = control.sink().handshakes("a");
  control.Advance(control.now_ms() + 3 * config.failed_retry_ms + 100);
  EXPECT_GT(control.sink().handshakes("a"), control_handshakes);
}

namespace {

// Brings two paths up, congests them together for one stretch (which
// merges them into a shared bottleneck group with a cap), lets the queue
// calm down and reports whether any probe padding went out afterwards -
// the observable of a group probe. A quota above 0 is applied to the
// path of the same letter; 0 leaves it unquotaed.
void RunGroupProbe(int quota_a, int quota_b, bool* saw_probe) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  if (quota_a > 0) {
    h.controller().SetPathQuota("a", quota_a);
  }
  if (quota_b > 0) {
    h.controller().SetPathQuota("b", quota_b);
  }
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  ASSERT_TRUE(h.SnapshotOf("a").active);
  ASSERT_TRUE(h.SnapshotOf("b").active);

  // Congest both paths together: a uniform 25% loss above the paths'
  // random floor plus a uniform 10 ms queue delay (echoes of 50 ms against
  // a 40 ms base) crosses the congestion line on both paths in the same
  // ticks, without tripping the jitter or divergence rules of the
  // stability check. One shared sighting merges them and sets the group
  // cap.
  h.loss_ratio_ = 0.6;
  int64_t end = h.now_ms() + 250;
  while (h.now_ms() < end) {
    h.Advance(h.now_ms() + 5);
    PingEchoMessage echo;
    echo.seq = 1;
    echo.send_time_us = (h.now_ms() - 60) * 1000;
    echo.recv_time_us = h.now_ms() * 1000;
    h.controller().OnPingEcho("a", echo, Timestamp::Millis(h.now_ms()));
    h.controller().OnPingEcho("b", echo, Timestamp::Millis(h.now_ms()));
  }
  h.loss_ratio_ = 0.0;
  ASSERT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group)
      << "the two paths never merged into a group";

  // The queue calms (the harness echoes are back at 40 ms) and the group
  // may probe its cap as a whole, which pushes padding while it runs.
  *saw_probe = false;
  end = h.now_ms() + 3000;
  while (h.now_ms() < end) {
    h.Advance(h.now_ms() + 5);
    for (const SchedulerPath& path :
         h.controller().SchedulerPaths(Timestamp::Millis(h.now_ms()))) {
      if (path.padding) {
        *saw_probe = true;
      }
    }
  }
}

}  // namespace

TEST(PathControllerQuotaTest, GroupProbeSuppressedWhenTheCapUsesTheGroupsQuota) {
  // The control run shows the group probe really fires without a quota,
  // so the assertion below can detect it.
  bool control_probed = false;
  RunGroupProbe(/*quota_a=*/0, /*quota_b=*/0, &control_probed);
  EXPECT_TRUE(control_probed) << "control run never group probed";

  // Both members quotaed: the shared cap (the congestion verdict lands it
  // at the backoff floor here) is past what the group's quotas together
  // pay for, so pushing further is past the lease and the probe stays
  // silent. One quotaed member is not enough to silence the group any
  // more - that gate was the leased session's estimate ratchet.
  bool quota_probed = false;
  RunGroupProbe(/*quota_a=*/1000, /*quota_b=*/1000, &quota_probed);
  EXPECT_FALSE(quota_probed)
      << "group probe ran while the cap used the group's whole quota";

  // One member at its own ceiling, the other unlimited: the group has
  // room left, its probe runs, and the quota clamps the member's share
  // where it always did.
  bool half_quota_probed = false;
  RunGroupProbe(/*quota_a=*/1000, /*quota_b=*/0, &half_quota_probed);
  EXPECT_TRUE(half_quota_probed)
      << "one quotaed member silenced the whole group's probe";
}

TEST(PathControllerQuotaTest, GroupProbeRunsWhenMembersSitAtTheirQuotaCeiling) {
  // The demo's shape: every member leased at kMaxPathBandwidthKbps, the
  // estimates grown up against that ceiling. The group's quota sum is
  // far above the cap the congestion verdict wrote, so the probe - the
  // only thing that can ever raise the cap - runs.
  bool ceiling_probed = false;
  RunGroupProbe(/*quota_a=*/kMaxPathBandwidthKbps,
                /*quota_b=*/kMaxPathBandwidthKbps, &ceiling_probed);
  EXPECT_TRUE(ceiling_probed)
      << "members at their quota ceiling silenced the group probe";
}

namespace {

// One shared-overload sighting: 250 ms of a 60 ms echo delay on both
// paths - the recipe that flags congestion on both members of a group
// in the same ticks (the RunGroupProbe fixture's) without tripping the
// jitter rules of the stability check. With `loss` (the default) the
// reports also carry 60% loss, which is what turns the per member
// backoffs hard and the delivery-loss sighting on.
void CongestBoth(ControllerHarness& h, bool loss = true) {
  h.loss_ratio_ = loss ? 0.6 : 0.0;
  const int64_t end = h.now_ms() + 250;
  while (h.now_ms() < end) {
    h.Advance(h.now_ms() + 5);
    PingEchoMessage echo;
    echo.seq = 1;
    echo.send_time_us = (h.now_ms() - 60) * 1000;
    echo.recv_time_us = h.now_ms() * 1000;
    h.controller().OnPingEcho("a", echo, Timestamp::Millis(h.now_ms()));
    h.controller().OnPingEcho("b", echo, Timestamp::Millis(h.now_ms()));
  }
  h.loss_ratio_ = 0.0;
}

// The summed shaping rate of the group: with a cap written, the shares
// sum to it no matter how the per path capacities moved.
int64_t GroupRateSum(ControllerHarness& h) {
  int64_t sum = 0;
  for (const std::string& id : {"a", "b"}) {
    sum += h.SnapshotOf(id).rate_kbps;
  }
  return sum;
}

// Delay-only congestion stimulus on the paths in `ids`: short pulses of
// echoes at `delay_ms` (150 against the harness's 40 ms base), no loss.
// The pulse form is forced by the two lines the stimulus has to walk
// between: the queue delay must settle over the 30 ms congestion line,
// which a held mix only does at echoes past ~118 ms, while the jitter
// the same mix feeds the stability check converges to the echo jump
// itself - 110 ms at 150 - and the limit is 60. A held stimulus cannot
// satisfy both; a 25 ms pulse crosses the congestion line on its third
// tick with the jitter only a third of the way there, and the calm
// after lets both decay back. One pulse is one backoff: the hold the
// backoff sets (2 rtt + 60) outlives the pulse it fired in.
void DelayEcho(ControllerHarness& h, std::initializer_list<const char*> ids,
               int64_t ms, int delay_ms = 150) {
  const int64_t end = h.now_ms() + ms;
  while (h.now_ms() < end) {
    const int64_t pulse_end = h.now_ms() + 25;
    while (h.now_ms() < pulse_end) {
      h.Advance(h.now_ms() + 5);
      PingEchoMessage echo;
      echo.seq = 1;
      echo.send_time_us = (h.now_ms() - delay_ms) * 1000;
      echo.recv_time_us = h.now_ms() * 1000;
      for (const char* id : ids) {
        h.controller().OnPingEcho(id, echo, Timestamp::Millis(h.now_ms()));
      }
    }
    h.Advance(h.now_ms() + 300);
  }
}

// Merges the paths into one bottleneck group with delay-only pulses
// (no loss: CongestBoth's loss stays in the 1500 ms window for over two
// seconds and the delivery-loss sighting would keep rewriting the cap
// under it). A pulse whose tick lands on an in-flight growth probe
// carries no congestion at all, so the pulses retry until the sighting
// has landed.
void MergeByPulses(ControllerHarness& h) {
  const int64_t deadline = h.now_ms() + 6000;
  while (h.SnapshotOf("a").bottleneck_group !=
             h.SnapshotOf("b").bottleneck_group &&
         h.now_ms() < deadline) {
    DelayEcho(h, {"a", "b"}, 60);
  }
  ASSERT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group)
      << "the sighting never merged the paths";
}

// True while a group probe step has its padding on the wire (the
// members' scheduler entries carry `padding`).
bool SawGroupPadding(ControllerHarness& h) {
  for (const SchedulerPath& path :
       h.controller().SchedulerPaths(Timestamp::Millis(h.now_ms()))) {
    if (path.padding) {
      return true;
    }
  }
  return false;
}

// A demand limited first sighting: both members shaped to their
// estimates (9700 each), the group pushes 6000 - under 90% of what the
// members were shaped to, and its loss folds into the 1500 ms window
// far under the delivery loss line. The quiet merge keeps what the
// members were shaped to; it does not write 1.1x of a demand the link
// never saw.
TEST(PathControllerSharedOverloadTest, QuietMergeKeepsWhatMembersWereShapedTo) {
  ControllerHarness h(PathControllerConfig{});
  // Quotas at the members' measured capacity: the shaping rates are
  // pinned at 9700 each, so growth probes (which a loopback calm walks
  // to the ceiling) cannot move the fixture's shape under the test.
  h.AddCandidate("a", false, 9700);
  h.AddCandidate("b", false, 9700);
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 3000;
  const int64_t shaped_before = GroupRateSum(h);
  ASSERT_EQ(shaped_before, 19400) << "the fixture's shape moved";
  // Delay only, no loss: both members cross the 30 ms queue delay line
  // on the same tick, before any backoff has touched their rates, and
  // the 1500 ms loss window stays clean for the rest of the test.
  MergeByPulses(h);
  h.Advance(h.now_ms() + 600);
  EXPECT_EQ(h.controller().estimate_counters().cap_keeps_quiet_merge, 1u);
  EXPECT_EQ(h.controller().estimate_counters().cap_writes_saturated, 0u);
  // The merge keeps what the members were shaped to (within the noise
  // of the stimulus' own tick); it does not write 1.1x of the pushed
  // demand, which is 6600 here.
  EXPECT_NEAR(GroupRateSum(h), shaped_before, 250)
      << "the quiet merge did not keep the shaped rates";
}

TEST(PathControllerSharedOverloadTest,
     SharedOverloadKeepsTheCapOfADemandLimitedGroup) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", false, 9700);
  h.AddCandidate("b", false, 9700);
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);

  // First sighting, demand limited: the merge keeps the shaped rates
  // (see QuietMergeKeepsWhatMembersWereShapedTo) - the cap is 19400, not
  // 1.1x of the pushed 6000. Delay only, so no loss rides the window.
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 3000;
  MergeByPulses(h);
  h.Advance(h.now_ms() + 600);
  const int64_t cap_after_sighting = GroupRateSum(h);
  ASSERT_GT(cap_after_sighting, 15000)
      << "the quiet merge did not keep the shaped rates (1.1x of the "
         "pushed 6000 would be 6600)";

  // Demand limited sighting: the group now pushes 500 kbps against a
  // cap of ~19400. The congestion is the probes' padding queueing, not
  // the link shrinking - the cap keeps. Delay only again: a lossy
  // sighting here would be a delivery loss sighting, which is the other
  // test's business.
  h.sent_kbps_ = 250;
  h.data_kbps_ = 250;
  h.Advance(h.now_ms() + 600);
  DelayEcho(h, {"a", "b"}, 60);
  h.Advance(h.now_ms() + 5);
  EXPECT_GT(GroupRateSum(h), cap_after_sighting * 2 / 3)
      << "a demand limited sighting cut the cap (a cut would land at "
         "1.1x the pushed ~1000, not within a third of the cap)";
  h.Advance(h.now_ms() + 600);
  EXPECT_GT(GroupRateSum(h), cap_after_sighting * 2 / 3)
      << "the calm after the sighting rewrote the cap";
}

TEST(PathControllerSharedOverloadTest,
     SharedOverloadCutsTheCapOfASaturatedGroup) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  // Quotas of 2500 make both members saturate at 5000 of push: the
  // first sighting is a saturated one at small numbers.
  h.controller().SetPathQuota("a", 2500);
  h.controller().SetPathQuota("b", 2500);
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 2500;
  h.data_kbps_ = 2500;
  CongestBoth(h);
  h.Advance(h.now_ms() + 200);
  ASSERT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group)
      << "the sighting never merged the paths";
  // The quota view of the cap: the shares are 2750 each, clamped to the
  // 2500 the members are paid for.
  ASSERT_EQ(GroupRateSum(h), 5000);

  // The quota is gone and the members push 10000 - well past 90% of the
  // 5500 the first sighting wrote. The link really is the limit now and
  // the cap is rewritten from the delivery: 1.1x 10000 = 11000. The
  // second sighting runs back to back with the first - no calm in
  // between for a probe to walk the cap past the push.
  h.controller().SetPathQuota("a", 0);
  h.controller().SetPathQuota("b", 0);
  h.sent_kbps_ = 5000;
  h.data_kbps_ = 2500;
  CongestBoth(h);
  h.Advance(h.now_ms() + 5);
  EXPECT_NEAR(GroupRateSum(h), 11000, 50)
      << "a saturated sighting did not rewrite the cap";
}

// The rate-weighted delivery loss of a sighting cuts a quiet group's
// cap even though the group was nowhere near it: the wire really did
// shrink under them.
TEST(PathControllerSharedOverloadTest, DeliveryLossCutsAQuietGroupsCap) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", false, 9700);
  h.AddCandidate("b", false, 9700);
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 3000;
  MergeByPulses(h);
  h.Advance(h.now_ms() + 600);
  ASSERT_GT(GroupRateSum(h), 15000)
      << "the quiet merge did not keep the shaped rates";

  // Real, sustained delivery loss: 60% above the paths' floor for a
  // window and a half, with the shared echo delay that keeps the
  // sighting alive. The weighted excess is 0.6 of the push - far over
  // the 15% line - so the cap is cut to 1.1x what the members delivered.
  h.loss_ratio_ = 0.6;
  const int64_t end = h.now_ms() + 1600;
  while (h.now_ms() < end) {
    h.Advance(h.now_ms() + 5);
    PingEchoMessage echo;
    echo.seq = 1;
    echo.send_time_us = (h.now_ms() - 60) * 1000;
    echo.recv_time_us = h.now_ms() * 1000;
    h.controller().OnPingEcho("a", echo, Timestamp::Millis(h.now_ms()));
    h.controller().OnPingEcho("b", echo, Timestamp::Millis(h.now_ms()));
  }
  h.loss_ratio_ = 0.0;
  h.Advance(h.now_ms() + 200);
  EXPECT_GE(h.controller().estimate_counters().cap_writes_delivery, 1u);
  const int64_t after = GroupRateSum(h);
  EXPECT_GT(after, 2 * kMinPathBandwidthKbps);
  EXPECT_LT(after, 19400) << "the delivery loss never cut the cap";
}

// A group probe whose padding never goes out has no verdict: the cap is
// restored, the group stays, and nothing counts as a failure.
// The first shared overload of an unproven cap, overdriven: the members
// push far more than the wire carries (the startup that sums ten honest
// per path estimates over one shared uplink). The quiet merge would keep
// the shaped sum - a bound nothing ever tested - and the overload pools
// in a queue the cap never sees. The overdrive sighting writes the cap
// from what came through instead.
TEST(PathControllerSharedOverloadTest,
     OverdrivenFirstSightingWritesTheDelivery) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", false, 9700);
  h.AddCandidate("b", false, 9700);
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  // Push 6000 per member, deliver 1500 (the fixture feeds both paths
  // from shared counters, so the windows read a push of 12000 against a
  // delivery of 6000 - twice over the 1.5x ratio). Delay only - a lossy
  // first sighting is the delivery-loss sighting's business, and its
  // counter is a different one. The media flows for 600 ms before the
  // overload starts, which is what the real startup looks like too: the
  // sighting windows are full when the first shared congestion fires.
  h.sent_kbps_ = 6000;
  h.data_kbps_ = 1500;
  h.Advance(h.now_ms() + 600);
  // The first joint congested tick reads full windows: the overdrive
  // sighting writes the delivery instead of the quiet merge keeping the
  // shaped sum.
  MergeByPulses(h);
  h.Advance(h.now_ms() + 300);
  // The cap is 1.1x of what came through (2 x 3000 x 1.1 = 6600), not
  // the shaped 19400 and not 1.1x of the pushed 12000.
  EXPECT_NEAR(GroupRateSum(h), 6600, 350)
      << "the overdriven sighting kept the shaped sum or wrote the push";
  EXPECT_EQ(h.controller().estimate_counters().cap_writes_overdrive, 1u);
  // The cap is proven now: more overload sightings do not rewrite it
  // (and the counter does not grow).
  DelayEcho(h, {"a", "b"}, 300);
  h.Advance(h.now_ms() + 300);
  EXPECT_EQ(h.controller().estimate_counters().cap_writes_overdrive, 1u);
}

TEST(PathControllerSharedOverloadTest, UnissuedStepIsInconclusive) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 3000;
  MergeByPulses(h);
  h.Advance(h.now_ms() + 600);
  const int64_t cap_written = GroupRateSum(h);
  ASSERT_GT(cap_written, 2 * kMinPathBandwidthKbps);

  // Four seconds of calm with media flowing: the group probes over and
  // over, the scheduler gives the media priority, and none of the asked
  // padding goes out (the fixture feeds no probe bytes). Every verdict
  // is inconclusive: the cap is where the sighting put it, the group is
  // still a group, and nothing was counted as failed.
  h.Advance(h.now_ms() + 4000);
  // Settle one probe cycle: a cap write that landed inside a running
  // step keeps the raised cap until that step's restore.
  h.Advance(h.now_ms() + 500);
  EXPECT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group);
  EXPECT_NEAR(GroupRateSum(h), cap_written, 200);
  EXPECT_EQ(h.controller().estimate_counters().group_probes_failed, 0u);
  EXPECT_GE(h.controller().estimate_counters().group_probes_unissued, 1u);
  EXPECT_EQ(h.controller().estimate_counters().dissolves, 0u);
}

// Holds an 80 ms echo delay on both members for `ms` - not the 25 ms
// pulse the sighting uses, but a stretch long enough that a probe step
// whose verdict falls inside it reads a queue that grew (~27 ms of
// queue delay over the mixed echoes). The delay is bounded by the
// stability check's jitter limit: a held 150 ms delay converges the
// jitter past it and evicts both members mid-step.
void HoldEchoDelay(ControllerHarness& h, int64_t ms, int64_t delay_ms = 80) {
  const int64_t end = h.now_ms() + ms;
  while (h.now_ms() < end) {
    h.Advance(h.now_ms() + 5);
    PingEchoMessage echo;
    echo.seq = 1;
    echo.send_time_us = (h.now_ms() - delay_ms) * 1000;
    echo.recv_time_us = h.now_ms() * 1000;
    h.controller().OnPingEcho("a", echo, Timestamp::Millis(h.now_ms()));
    h.controller().OnPingEcho("b", echo, Timestamp::Millis(h.now_ms()));
  }
}

// The refused re-ask (M8-A): a demand limited group's step whose padding
// went out and whose queue the link could not drain reads the link's own
// delivery instead of restoring the cap. This is the correction that
// does not wait for a loss window to fill - the ask went out, the answer
// came back, the cap moves at once.
TEST(PathControllerSharedOverloadTest, RefusedReaskWritesTheLinksDelivery) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  // The quiet merge keeps the shaped 19400 - a cap nothing has tested
  // against a shared link, exactly the demand limited population the
  // re-ask reads.
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 1500;
  MergeByPulses(h);
  h.Advance(h.now_ms() + 600);
  const int64_t cap_before = GroupRateSum(h);
  ASSERT_GT(cap_before, 15000)
      << "the quiet merge did not keep the shaped rates";

  // The link changed under the cap: the members push 300 apiece while
  // the reports deliver 6000 together, the step's padding goes out, and
  // the echoes come back through the queue the step filled. The verdict
  // reads a delivery peak of 6000 and writes it at the shared
  // bottleneck's headroom - no loss window in between.
  h.sent_kbps_ = 300;
  h.data_kbps_ = 1500;
  h.group_padding_kbps_ = 12000;
  const int64_t deadline = h.now_ms() + 4000;
  bool stepped = false;
  while (h.controller().estimate_counters().cap_writes_refused_reask == 0 &&
         h.now_ms() < deadline) {
    if (SawGroupPadding(h)) {
      stepped = true;
      // The step is up; hold the queue deep until its verdict falls.
      HoldEchoDelay(h, 200);
    } else {
      h.Advance(h.now_ms() + 5);
    }
  }
  ASSERT_TRUE(stepped) << "no group probe ever pushed padding";
  ASSERT_GE(h.controller().estimate_counters().cap_writes_refused_reask, 1u)
      << "the queued re-ask never read the delivery";
  EXPECT_GE(h.controller().estimate_counters().group_probes_refused, 1u);
  // 1.1 x the 6000 the link delivered - the sighting's own semantics.
  // The members' shares follow the cap, so the shaping rates sum to it.
  EXPECT_NEAR(GroupRateSum(h), 6600, 400)
      << "the refused re-ask did not write the delivery at the headroom";
  EXPECT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group)
      << "the refused re-ask took the group apart";
}

// The same verdict on a group whose members ARE pushing against the cap
// is not the re-ask's business: the sightings own that evidence, and the
// step stays a non-answer (the cap is restored, nothing is counted).
TEST(PathControllerSharedOverloadTest, SaturatedReaskStillRestoresTheCap) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 1500;
  MergeByPulses(h);
  h.Advance(h.now_ms() + 600);
  const int64_t cap_before = GroupRateSum(h);
  ASSERT_GT(cap_before, 15000);

  // Push 18000 apiece - at 90% of the 19400 cap - with the reports
  // delivering 6000: the step queues, but the group is not demand
  // limited, so the verdict is the old one. (The members' own backoffs
  // cut their estimates; the shares still sum to the cap.)
  h.sent_kbps_ = 18000;
  h.data_kbps_ = 1500;
  h.group_padding_kbps_ = 12000;
  const int64_t deadline = h.now_ms() + 4000;
  while (!SawGroupPadding(h) && h.now_ms() < deadline) {
    h.Advance(h.now_ms() + 5);
  }
  ASSERT_TRUE(SawGroupPadding(h)) << "no group probe ever pushed padding";
  // The step is up; hold the queue deep until its verdict falls.
  HoldEchoDelay(h, 200);
  EXPECT_EQ(h.controller().estimate_counters().cap_writes_refused_reask, 0u)
      << "a saturated group's queued step wrote the cap";
  EXPECT_EQ(h.controller().estimate_counters().group_probes_refused, 0u);
  EXPECT_NEAR(GroupRateSum(h), cap_before, 700)
      << "the saturated group's cap moved on a queued step";
  EXPECT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group);
}

// A re-ask that outruns what the link delivers - and does not queue -
// cannot bank its claim: the cap is clamped to what the link delivered
// (the step's own failed write). In this fixture the reports deliver a
// fixed rate and no queue ever forms, so every step whose ask passes the
// delivery lands here; the carried side of the verdict (the link's peak
// covering the ask) needs a real link to carry it and is pinned by the
// end to end runs.
TEST(PathControllerSharedOverloadTest, ReaskThatOvershootsClampsToDelivery) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 1500;
  MergeByPulses(h);
  h.Advance(h.now_ms() + 600);
  const int64_t cap_before = GroupRateSum(h);
  ASSERT_GT(cap_before, 15000);

  // The reports deliver 12000 together; the step asks the raised cap
  // (19400 + 1.3x the delivery) with its padding going out cleanly, no
  // delay rides the echoes. The delivery never covers the ask: the cap
  // is clamped to the delivery at the headroom instead of keeping the
  // raise.
  h.sent_kbps_ = 300;
  h.data_kbps_ = 3000;
  h.group_padding_kbps_ = 12000;
  const int64_t deadline = h.now_ms() + 3000;
  while (h.controller().estimate_counters().group_probes_carried == 0 &&
         h.controller().estimate_counters().group_probes_failed == 0 &&
         h.now_ms() < deadline) {
    h.Advance(h.now_ms() + 5);
  }
  EXPECT_GE(h.controller().estimate_counters().group_probes_failed +
                h.controller().estimate_counters().group_probes_carried,
            1u)
      << "no conclusive verdict ever fell";
  EXPECT_EQ(h.controller().estimate_counters().cap_writes_refused_reask, 0u)
      << "a non-queued step wrote the refused cap";
  // The delivery (12000) at the headroom, within the step's noise - not
  // the 19400 claim and not the raised ask.
  EXPECT_LT(GroupRateSum(h), cap_before)
      << "an ask the delivery never covered kept its raise";
  EXPECT_GT(GroupRateSum(h), kMinPathBandwidthKbps)
      << "the clamp fell to the floor";
  EXPECT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group);
}

// A group that decays - long without a shared sighting - carries its cap
// into its members: each keeps at least its share instead of falling
// back to whatever its individual estimate had been eroded to.
TEST(PathControllerSharedOverloadTest, DisbandCarriesTheCapIntoThePaths) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 3000;
  MergeByPulses(h);
  h.Advance(h.now_ms() + 600);
  const int64_t cap_written = GroupRateSum(h);
  ASSERT_GT(cap_written, 2 * kMinPathBandwidthKbps);

  // Erode both members with a hard sighting: their estimates come down
  // to what they delivered, well under their share of the cap. (One
  // member alone would be read as divergence and evicted - the
  // stability check hunts exactly that.)
  CongestBoth(h);
  h.Advance(h.now_ms() + 200);
  ASSERT_LT(h.SnapshotOf("a").bandwidth_kbps, cap_written / 2);
  ASSERT_LT(h.SnapshotOf("b").bandwidth_kbps, cap_written / 2);
  const int64_t a_eroded = h.SnapshotOf("a").bandwidth_kbps;
  const int64_t b_eroded = h.SnapshotOf("b").bandwidth_kbps;

  // Eleven seconds without a sighting: the group decays. The members
  // come out with their share of the cap, not their eroded estimates.
  h.Advance(h.now_ms() + 11000);
  EXPECT_NE(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group)
      << "the group never decayed";
  EXPECT_GT(h.SnapshotOf("a").bandwidth_kbps, a_eroded);
  EXPECT_GT(h.SnapshotOf("b").bandwidth_kbps, b_eroded);
}

// A group probe's burst flags its own members: the echoes come back
// through the step's own queue for a round trip and a tail. Inside the
// window the delay evidence is exempt - the estimates and the group
// hold; the same stimulus after the window backs them off again.
TEST(PathControllerProbeBurstTest, GroupProbeBurstDoesNotFlagItsMembers) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 3000;
  // The merge rides a delay-only sighting: loss would leave its 1500 ms
  // window congested for over a second after the merge, and loss
  // evidence is exactly what the exemption must not silence. A pulse
  // whose tick lands on an in-flight growth probe carries no congestion
  // at all (a probing path flags nothing), so the pulses retry until the
  // sighting has landed.
  const int64_t merge_deadline = h.now_ms() + 6000;
  while (h.SnapshotOf("a").bottleneck_group !=
             h.SnapshotOf("b").bottleneck_group &&
         h.now_ms() < merge_deadline) {
    DelayEcho(h, {"a", "b"}, 60);
  }
  ASSERT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group)
      << "the sighting never merged the paths";
  h.Advance(h.now_ms() + 600);
  const int before = static_cast<int>(GroupRateSum(h));
  ASSERT_GT(before, 2 * kMinPathBandwidthKbps);
  const int group = h.SnapshotOf("a").bottleneck_group;

  // A probe starts on the next tick; wait until its padding is on the
  // wire, then feed the members their own burst's echo delay. The
  // estimates must not move.
  const int64_t deadline = h.now_ms() + 2000;
  while (!SawGroupPadding(h) && h.now_ms() < deadline) {
    h.Advance(h.now_ms() + 5);
  }
  ASSERT_TRUE(SawGroupPadding(h)) << "no group probe started";
  const int64_t capacity_before =
      h.SnapshotOf("a").bandwidth_kbps + h.SnapshotOf("b").bandwidth_kbps;
  DelayEcho(h, {"a", "b"}, 100);
  h.Advance(h.now_ms() + 100);
  EXPECT_EQ(h.SnapshotOf("a").bandwidth_kbps + h.SnapshotOf("b").bandwidth_kbps,
            capacity_before)
      << "the burst backed its members off";
  EXPECT_EQ(h.SnapshotOf("a").bottleneck_group, group);
  EXPECT_GE(h.controller().estimate_counters().probe_burst_exemptions, 1u);

  // The same stimulus well after the window: the delay and the loss
  // are real evidence now, and the estimates come down.
  h.Advance(h.now_ms() + 600);
  CongestBoth(h);
  h.Advance(h.now_ms() + 100);
  EXPECT_LT(h.SnapshotOf("a").bandwidth_kbps + h.SnapshotOf("b").bandwidth_kbps,
            capacity_before);
  EXPECT_GE(h.controller().estimate_counters().backoffs_hard +
                h.controller().estimate_counters().backoffs_soft,
            1u);
}

// The boundary of the burst window: inside it the evidence is still
// exempt; held past it, the same delay bites.
TEST(PathControllerProbeBurstTest, DelayAfterTheBurstWindowStillFlags) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 3000;
  // Delay-only merge, as in the burst test above: no loss residue, and
  // the pulses retry past any growth probe in flight.
  const int64_t merge_deadline = h.now_ms() + 6000;
  while (h.SnapshotOf("a").bottleneck_group !=
             h.SnapshotOf("b").bottleneck_group &&
         h.now_ms() < merge_deadline) {
    DelayEcho(h, {"a", "b"}, 60);
  }
  ASSERT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group)
      << "the sighting never merged the paths";
  h.Advance(h.now_ms() + 600);
  const int before = static_cast<int>(GroupRateSum(h));
  ASSERT_GT(before, 2 * kMinPathBandwidthKbps);

  const int64_t deadline = h.now_ms() + 2000;
  while (!SawGroupPadding(h) && h.now_ms() < deadline) {
    h.Advance(h.now_ms() + 5);
  }
  ASSERT_TRUE(SawGroupPadding(h));
  // The window is step (40) + RTT (40) + tail (150) = 230 ms after the
  // step began. A stimulus inside it does not bite; the same delay
  // held past the window does.
  const int64_t capacity_before =
      h.SnapshotOf("a").bandwidth_kbps + h.SnapshotOf("b").bandwidth_kbps;
  DelayEcho(h, {"a", "b"}, 100);
  h.Advance(h.now_ms() + 100);
  EXPECT_EQ(h.SnapshotOf("a").bandwidth_kbps + h.SnapshotOf("b").bandwidth_kbps,
            capacity_before);
  h.Advance(h.now_ms() + 600);
  CongestBoth(h);
  h.Advance(h.now_ms() + 100);
  EXPECT_LT(h.SnapshotOf("a").bandwidth_kbps + h.SnapshotOf("b").bandwidth_kbps,
            capacity_before);
}

// A cap at the group's quota sum is the lease's word, not the link's:
// the probe stops asking (no padding for the recheck period) and the
// members' rates stay at what the lease pays for.
TEST(PathControllerGroupProbeTest, NoProbeAtTheGroupsCeiling) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  // No quota yet: the quiet merge writes the shaped sum and the group
  // probes run - the fixture sees their padding. The merge rides
  // delay-only pulses (no loss: its 1500 ms window would outlive the
  // setup), retried past any growth probe a pulse's tick lands on.
  h.sent_kbps_ = 1000;
  h.data_kbps_ = 1000;
  const int64_t merge_deadline = h.now_ms() + 6000;
  while (h.SnapshotOf("a").bottleneck_group !=
             h.SnapshotOf("b").bottleneck_group &&
         h.now_ms() < merge_deadline) {
    DelayEcho(h, {"a", "b"}, 60);
  }
  ASSERT_EQ(h.SnapshotOf("a").bottleneck_group,
            h.SnapshotOf("b").bottleneck_group)
      << "the sighting never merged the paths";
  const int64_t deadline = h.now_ms() + 2000;
  bool saw_padding = false;
  while (h.now_ms() < deadline) {
    h.Advance(h.now_ms() + 5);
    saw_padding = saw_padding || SawGroupPadding(h);
  }
  ASSERT_TRUE(saw_padding) << "the group never probed below the ceiling";

  // The lease caps the group at 6000. The cap (19400) is past it: the
  // probes go quiet - no padding for a second and a half - and the
  // members' rates are the quota sum. A step that began before the quota
  // landed still has its padding on the wire for one step; let it
  // finish, and its inconclusive verdict restore the cap, first.
  h.controller().SetPathQuota("a", 3000);
  h.controller().SetPathQuota("b", 3000);
  h.Advance(h.now_ms() + 300);
  const int64_t quiet_from = h.now_ms();
  bool padding_in_quiet = false;
  while (h.now_ms() < quiet_from + 1500) {
    h.Advance(h.now_ms() + 5);
    padding_in_quiet = padding_in_quiet || SawGroupPadding(h);
  }
  EXPECT_FALSE(padding_in_quiet) << "the group probed past its lease";
  EXPECT_EQ(GroupRateSum(h), 6000);
}

// The four backoff tests below run a single leased path whose quota
// (1900) sits under the backoff floor: the quota binds at every estimate
// the tests can reach, so neither a growth probe nor a group probe can
// ever run and the only thing that can move the estimate is the
// stimulus. The connect probe is exempt from the quota, so the estimate
// starts at the measured 9700.

// A path that is not using its rate and is not losing takes the soft
// step: the estimate multiplies by the backoff factor once, holds, and
// earns no eviction credit.
TEST(PathControllerBackoffTest, QuietPathKeepsItsEstimateThroughAFlag) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", false, 1900);
  h.Start();
  h.CompleteHandshake("a");
  h.Advance(600);
  ASSERT_EQ(h.SnapshotOf("a").bandwidth_kbps, 9700)
      << "the connect probe did not measure 9700";

  DelayEcho(h, {"a"}, 120);
  h.Advance(h.now_ms() + 5);
  const PathSnapshot after = h.SnapshotOf("a");
  EXPECT_EQ(after.bandwidth_kbps, 8245)
      << "the quiet path did not take the soft step (0.85 x 9700)";
  EXPECT_EQ(h.controller().estimate_counters().backoffs_soft, 1u);
  EXPECT_EQ(h.controller().estimate_counters().backoffs_hard, 0u);
  EXPECT_EQ(after.overuse_events, 0)
      << "a soft backoff earned an eviction credit";
  EXPECT_TRUE(after.active);
  EXPECT_EQ(after.evictions, 0);
}

// A path that used its credit is pushing a real queue: the backoff cuts
// to what it delivered, not to its own estimate.
TEST(PathControllerBackoffTest, SaturatedPathBacksOffToWhatItDelivers) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", false, 1900);
  h.Start();
  h.CompleteHandshake("a");
  h.Advance(600);
  ASSERT_EQ(h.SnapshotOf("a").bandwidth_kbps, 9700);
  // The offer starts here: with the 1900 quota pinning the shaping rate,
  // an earlier offer would read as saturation and walk the estimate to
  // the ceiling before the stimulus. The quarter second fills the 100 ms
  // sent window the credit check reads, so the path is using its rate
  // when the pulse arrives. (The estimate climbs to the ceiling meanwhile
  // - the backoff cuts to the delivery, so where it started from does
  // not matter.)
  h.data_kbps_ = 3000;
  h.sent_kbps_ = 3000;
  h.Advance(h.now_ms() + 250);

  // One pulse, read at its last tick. The estimator's ambient growth
  // reopens the estimate for a path that keeps pushing - the offer stays
  // past 85% of the quota-clamped rate after any cut - so the exact
  // target is readable only while the pulse lasts; a held stimulus would
  // read the recovery, not the cut.
  const int64_t pulse_end = h.now_ms() + 25;
  while (h.now_ms() < pulse_end) {
    h.Advance(h.now_ms() + 5);
    PingEchoMessage echo;
    echo.seq = 1;
    echo.send_time_us = (h.now_ms() - 150) * 1000;
    echo.recv_time_us = h.now_ms() * 1000;
    h.controller().OnPingEcho("a", echo, Timestamp::Millis(h.now_ms()));
  }
  const PathSnapshot after = h.SnapshotOf("a");
  EXPECT_GE(after.bandwidth_kbps, 2550)
      << "the cut went under what the path delivered";
  EXPECT_LE(after.bandwidth_kbps, 2950)
      << "the saturated path did not cut to 0.85 x the 3000 it delivered "
         "(a soft backoff from the ceiling would land near 8500)";
  EXPECT_EQ(h.controller().estimate_counters().backoffs_hard, 1u);
  EXPECT_EQ(h.controller().estimate_counters().backoffs_soft, 0u);
  EXPECT_EQ(after.overuse_events, 1)
      << "a hard backoff did not earn its eviction credit";
}

// Loss above the floor with a queue is hard evidence even on a path that
// uses none of its rate: the backoff cuts to what it delivered, to the
// floor here, and a single one does not evict.
TEST(PathControllerBackoffTest, LossMakesTheBackoffHard) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", false, 1900);
  h.Start();
  h.CompleteHandshake("a");
  h.data_kbps_ = 1000;
  h.Advance(600);
  ASSERT_EQ(h.SnapshotOf("a").bandwidth_kbps, 9700);

  // The loss feeds continuously: the 1500 ms window reads it long before
  // it decays, and the pulses keep the queue deep enough (the > 5 ms the
  // loss evidence asks for) for the evidence to count. The first pulse's
  // window is still too thin to clear the 5% line; the second's is not.
  h.loss_ratio_ = 0.6;
  DelayEcho(h, {"a"}, 700);
  h.loss_ratio_ = 0.0;
  h.Advance(h.now_ms() + 5);
  const PathSnapshot after = h.SnapshotOf("a");
  EXPECT_EQ(after.bandwidth_kbps, 2000)
      << "the loss evidence did not cut the estimate to the floor";
  EXPECT_GE(h.controller().estimate_counters().backoffs_hard, 1u);
  // The first pulse flags by delay alone - the loss window is still too
  // thin to clear the 5% line - so one soft step precedes the hard ones.
  EXPECT_LE(h.controller().estimate_counters().backoffs_soft, 1u);
  EXPECT_TRUE(after.active) << "one hard backoff evicted the path";
  EXPECT_EQ(after.evictions, 0);
}

// Soft backoffs never enter the eviction ledger: as many of them as the
// sustained-overuse rule wants, and the path is still there. The same
// ledger fed by hard backoffs evicts - the contrast pins both halves of
// the rule.
TEST(PathControllerBackoffTest, SoftBackoffNeverCountsTowardEviction) {
  ControllerHarness h(PathControllerConfig{});
  // Two paths, both under the floor-pinned quota: the contrast needs a
  // peer, because a load verdict on the last live path is demoted rather
  // than evicted (see LastLivePathIsDemotedNotEvicted).
  h.AddCandidate("a", false, 1900);
  h.AddCandidate("b", false, 1900);
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  ASSERT_EQ(h.SnapshotOf("a").bandwidth_kbps, 9700);
  ASSERT_EQ(h.SnapshotOf("b").bandwidth_kbps, 9700);

  // Eight soft pulses: the estimate steps down by the backoff factor
  // each time (the backoff hold outlives its pulse, and the next pulse
  // comes after it), never leaving the usable band, never counting
  // toward an eviction.
  DelayEcho(h, {"a", "b"}, 8 * 325);
  EXPECT_GE(h.controller().estimate_counters().backoffs_soft, 4u);
  EXPECT_EQ(h.controller().estimate_counters().backoffs_hard, 0u);
  for (const char* id : {"a", "b"}) {
    const PathSnapshot soft = h.SnapshotOf(id);
    EXPECT_EQ(soft.overuse_events, 0);
    EXPECT_EQ(soft.evictions, 0);
    EXPECT_TRUE(soft.active);
    EXPECT_GE(soft.bandwidth_kbps, 2000);
  }

  // The contrast: the same ledger fed by hard backoffs evicts on the
  // fourth one inside the sustained window. Both paths take it - a load
  // verdict on the last live path is demoted, not evicted, so the
  // eviction has to land on a path whose peer is still up. The pulses
  // come every 200 ms (a cadence `DelayEcho`'s calm cannot make), and
  // the hold a backoff sets (2 x 66 + 60) just fits under it, so the
  // ledger accumulates faster than its 600 ms window forgets.
  h.data_kbps_ = 1000;
  h.loss_ratio_ = 0.6;
  const int64_t deadline = h.now_ms() + 4000;
  while (h.now_ms() < deadline && h.SnapshotOf("a").active &&
         h.SnapshotOf("b").active) {
    const int64_t pulse_end = h.now_ms() + 25;
    while (h.now_ms() < pulse_end) {
      h.Advance(h.now_ms() + 5);
      PingEchoMessage echo;
      echo.seq = 1;
      echo.send_time_us = (h.now_ms() - 100) * 1000;
      echo.recv_time_us = h.now_ms() * 1000;
      h.controller().OnPingEcho("a", echo, Timestamp::Millis(h.now_ms()));
      h.controller().OnPingEcho("b", echo, Timestamp::Millis(h.now_ms()));
    }
    h.Advance(h.now_ms() + 175);
  }
  const bool a_evicted = !h.SnapshotOf("a").active;
  const bool b_evicted = !h.SnapshotOf("b").active;
  EXPECT_TRUE(a_evicted || b_evicted)
      << "four hard backoffs at the floor did not evict";
  const PathSnapshot& out = a_evicted ? h.SnapshotOf("a") : h.SnapshotOf("b");
  EXPECT_EQ(out.last_evict_reason, "sustained overload below 2 Mbps");
  EXPECT_GE(h.controller().estimate_counters().backoffs_hard, 4u)
      << "the eviction did not run through the hard backoffs";
}

// A load verdict on the last live path is demoted, not evicted: the
// estimate goes to the floor, the ledger clears, and the path - the only
// thing between the session and a blackout - stays.
TEST(PathControllerEvictionTest, LastLivePathIsDemotedNotEvicted) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", false, 1900);
  h.Start();
  h.CompleteHandshake("a");
  h.Advance(600);
  ASSERT_EQ(h.SnapshotOf("a").bandwidth_kbps, 9700);

  // The same recipe the soft/hard contrast uses: sustained loss at a
  // thin delivery walks the estimate to the floor and accumulates the
  // sustained-overuse ledger, which evicts at the fourth mark. On the
  // last live path every such verdict demotes instead.
  h.data_kbps_ = 1000;
  h.loss_ratio_ = 0.6;
  const int64_t deadline = h.now_ms() + 4000;
  int pulses = 0;
  while (h.now_ms() < deadline && pulses < 12) {
    const int64_t pulse_end = h.now_ms() + 25;
    while (h.now_ms() < pulse_end) {
      h.Advance(h.now_ms() + 5);
      PingEchoMessage echo;
      echo.seq = 1;
      echo.send_time_us = (h.now_ms() - 100) * 1000;
      echo.recv_time_us = h.now_ms() * 1000;
      h.controller().OnPingEcho("a", echo, Timestamp::Millis(h.now_ms()));
    }
    h.Advance(h.now_ms() + 175);
    ++pulses;
  }
  const PathSnapshot after = h.SnapshotOf("a");
  EXPECT_TRUE(after.active)
      << "the last live path was evicted by a load verdict";
  EXPECT_EQ(after.evictions, 0);
  EXPECT_GE(h.controller().estimate_counters().demotions, 1u);
  EXPECT_EQ(after.bandwidth_kbps, 2000)
      << "the demotion did not leave the estimate at the floor";
}

// A verdict about the path itself - feedback lost - is not a load
// verdict: it evicts even the last live path, and the way back is the
// full cooldown plus a fresh handshake, not the fast readmission.
TEST(PathControllerEvictionTest, FeedbackLostPathStillTakesTheFullHandshake) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a", false, 1900);
  h.Start();
  h.CompleteHandshake("a");
  h.Advance(600);
  ASSERT_TRUE(h.SnapshotOf("a").active);
  const int handshakes_at_eviction = h.sink().handshakes("a");

  // The feedback dies: nothing reaches the controller for this path
  // again. The path is the last live one, and it still goes.
  h.muted_.insert("a");
  // The selection drops a feedback-dead path at once; the verdict itself
  // lands after the death timer, and marks the path failed.
  const int64_t deadline = h.now_ms() + 3000;
  while (h.now_ms() < deadline &&
         h.SnapshotOf("a").phase != PathPhase::kFailed) {
    h.Advance(h.now_ms() + 20);
  }
  const PathSnapshot evicted = h.SnapshotOf("a");
  EXPECT_FALSE(evicted.active) << "a feedback-lost path was kept alive";
  EXPECT_EQ(evicted.phase, PathPhase::kFailed)
      << "the feedback never ran out";
  EXPECT_EQ(evicted.last_evict_reason, "feedback lost");
  EXPECT_EQ(h.controller().estimate_counters().demotions, 0u)
      << "a hard verdict was demoted";

  // Past the full cooldown the recovery restarts the handshake.
  h.Advance(h.now_ms() + 2500);
  EXPECT_GT(h.sink().handshakes("a"), handshakes_at_eviction)
      << "the recovery skipped the handshake";
}

// The whole set going silent at once - every path's feedback dying in the
// same window - is a link blink, not one path going bad. The verdict
// waits out the set-wide grace: the paths keep their phases and their
// capacities, and when the echoes come back the set is reselected at the
// next control pass without a handshake. (One path alone still takes the
// full death path - that is the test above.)
TEST(PathControllerEvictionTest, SetWideSilenceKeepsThePathsReady) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  ASSERT_TRUE(h.SnapshotOf("a").active);
  ASSERT_TRUE(h.SnapshotOf("b").active);
  const int handshakes_before = h.sink().handshakes("a") +
                                h.sink().handshakes("b");

  // Both paths lose feedback in the same window. Past the old death
  // timer (250 ms) and well into the grace, they must still be paths of
  // the set: not failed, not evicted, capacities untouched.
  h.muted_.insert("a");
  h.muted_.insert("b");
  h.Advance(h.now_ms() + 1100);
  const PathSnapshot a = h.SnapshotOf("a");
  const PathSnapshot b = h.SnapshotOf("b");
  EXPECT_NE(a.phase, PathPhase::kFailed)
      << "a set-wide silence took the full death path";
  EXPECT_NE(b.phase, PathPhase::kFailed)
      << "a set-wide silence took the full death path";
  EXPECT_EQ(a.evictions + b.evictions, 0)
      << "a set-wide silence evicted";
  EXPECT_GT(a.bandwidth_kbps, 0) << "the silence erased the capacity";
  EXPECT_EQ(h.sink().handshakes("a") + h.sink().handshakes("b"),
            handshakes_before)
      << "the silence restarted a handshake";

  // The echoes come back (the outage was a blink): the next control pass
  // reselects both, without a handshake in between.
  h.muted_.clear();
  h.Advance(h.now_ms() + 100);
  EXPECT_TRUE(h.SnapshotOf("a").active) << "the blink did not recover";
  EXPECT_TRUE(h.SnapshotOf("b").active) << "the blink did not recover";
  EXPECT_EQ(h.sink().handshakes("a") + h.sink().handshakes("b"),
            handshakes_before)
      << "the recovery shook hands";
}

// A silence that outlives the grace is a real outage: the verdict takes
// the full death path - evict, fail, and a fresh handshake on the way
// back.
TEST(PathControllerEvictionTest, LongOutageStillTakesTheFullHandshake) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  ASSERT_TRUE(h.SnapshotOf("a").active);
  const int handshakes_before = h.sink().handshakes("a");

  h.muted_.insert("a");
  h.muted_.insert("b");
  // The grace is 1000 ms on top of the 250 ms death timer; hold the
  // silence well past both.
  const int64_t deadline = h.now_ms() + 4000;
  while (h.now_ms() < deadline &&
         h.SnapshotOf("a").phase != PathPhase::kFailed) {
    h.Advance(h.now_ms() + 20);
  }
  EXPECT_EQ(h.SnapshotOf("a").phase, PathPhase::kFailed)
      << "the outage never took the paths down";
  EXPECT_EQ(h.SnapshotOf("a").last_evict_reason, "feedback lost");

  // The links come back: the recovery restarts the handshake.
  h.muted_.clear();
  h.Advance(h.now_ms() + 2500);
  EXPECT_GT(h.sink().handshakes("a"), handshakes_before)
      << "the recovery skipped the handshake";
}

// A blackout of the whole set right after media had been flowing is not a
// famine: for the hold window the ladders do not move; when the hold is
// out and the set is still dark, the famine sheds a rung as usual.
TEST(PathControllerBlackoutTest, BlackoutHoldsTheLaddersForItsHold) {
  ControllerHarness h(PathControllerConfig{});
  h.AddCandidate("a");
  h.AddCandidate("b");
  h.Start();
  h.CompleteHandshake("a");
  h.CompleteHandshake("b");
  h.Advance(600);
  h.sent_kbps_ = 3000;
  h.data_kbps_ = 3000;
  h.Advance(400);
  ASSERT_TRUE(h.SnapshotOf("a").active);
  const VideoResolution start_rung =
      h.controller().quality().target().resolution;

  // The whole set goes silent: both paths lose feedback within a window,
  // both are evicted (a hard verdict each - the second one is the last
  // live path and still goes), and the usable estimate falls to zero.
  h.muted_.insert("a");
  h.muted_.insert("b");
  const int64_t deadline = h.now_ms() + 1500;
  while (h.now_ms() < deadline &&
         (h.SnapshotOf("a").active || h.SnapshotOf("b").active)) {
    h.Advance(h.now_ms() + 20);
  }
  ASSERT_FALSE(h.SnapshotOf("a").active);
  ASSERT_FALSE(h.SnapshotOf("b").active);
  const int64_t blackout_started_at = h.now_ms();

  // Inside the hold: the rung stays where it was, and the holds count.
  h.Advance(blackout_started_at + 1200);
  EXPECT_EQ(h.controller().quality().target().resolution, start_rung)
      << "the ladders moved during the blackout hold";
  EXPECT_GE(h.controller().estimate_counters().blackout_holds, 1u);

  // The hold is 1500 ms; past it the zero usable is a famine again, and
  // the famine sheds its first rung after its dwell and confirm
  // (250 + 500 ms). Well past that the rung is down.
  h.Advance(blackout_started_at + 3200);
  EXPECT_NE(h.controller().quality().target().resolution, start_rung)
      << "the famine never shed a rung after the hold was out";
}

}  // namespace

// ---------------------------------------------------------------------------
// Quota counters in the scheduler
// ---------------------------------------------------------------------------

TEST(PathTransportTest, QuotaOverageIsNearlyZeroUnderSteadyRate) {
  // Media offered just under the path's shaped rate: the token bucket
  // lets a full bucket take one larger packet into debt, and that burst is
  // the only legitimate overage. Over the run it must stay near zero.
  std::map<std::string, std::pair<int, int>> paths = {{"a", {5000, 20}}};
  std::vector<SchedulerPath> scheduler_paths;
  SchedulerPath path;
  path.id = "a";
  path.rate_kbps = 5000;
  path.quota_bound = true;
  scheduler_paths.push_back(path);
  TransportPair pair(MakeSchedulerConfig(), paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);

  uint16_t sequence = 0;
  // 30 fps of ~17.7 kB frames: about 4.3 Mbps of media, parity fills the
  // rest of the 5 Mbps the path is shaped to.
  for (int frame = 0; frame < 45; ++frame) {
    for (int packet = 0; packet < 16; ++packet) {
      const bool marker = packet == 15;
      pair.scheduler().EnqueueRtp(
          MakeRtpPacket(sequence++, frame * 3000, marker, marker ? 400 : 1150),
          PacketOptions(), Timestamp::Millis(pair.now_ms()));
      ++sequence;
    }
    pair.RunUntil(pair.now_ms() + 33);
  }
  pair.RunUntil(pair.now_ms() + 400);

  const SchedulerStats stats = pair.scheduler().stats();
  const uint64_t sent = stats.media_bytes + stats.parity_bytes +
                        stats.rtx_bytes + stats.padding_bytes;
  EXPECT_GT(sent, 0u);
  EXPECT_LE(stats.quota_overage_bytes, sent / 100)
      << stats.quota_overage_bytes << " overage bytes of " << sent;
}

TEST(PathTransportTest, QuotaCutHaltsWireWithinOneTickAndCountsDrops) {
  // Rate 4000, then re-paths at 2000 with the quota bound flag: the wire
  // rate comes down to the new cap and the stale frame valve counts the
  // packets it had to drop while the quota starved the drain.
  std::map<std::string, std::pair<int, int>> paths = {{"a", {4000, 20}}};
  std::vector<SchedulerPath> scheduler_paths;
  SchedulerPath path;
  path.id = "a";
  path.rate_kbps = 4000;
  scheduler_paths.push_back(path);
  PathScheduler::Config config = MakeSchedulerConfig();
  config.frame_max_age_ms = 150;
  TransportPair pair(config, paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);

  const int64_t start = pair.now_ms();
  // A frame that stalls the path far past its age limit, small frames
  // behind it.
  uint16_t sequence = 0;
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
  pair.RunUntil(start + 100);
  const uint64_t sent_at_cut = pair.network().sent_bytes("a");
  SchedulerPath cut = path;
  cut.rate_kbps = 2000;
  cut.quota_bound = true;
  pair.scheduler().SetPaths({cut});
  pair.RunUntil(start + 500);

  // Wire rate at the new cap: 2000 kbps = 250 bytes per ms; over the 400
  // ms after the cut that is 100000 bytes, plus the burst of one bucket.
  const uint64_t sent_after_cut = pair.network().sent_bytes("a") - sent_at_cut;
  EXPECT_LE(sent_after_cut, 2000u * 125 * 400 / 1000 + 4000u)
      << sent_after_cut << " bytes in 400 ms at a 2000 kbps quota";
  EXPECT_GE(sent_after_cut, 15000u);

  const SchedulerStats stats = pair.scheduler().stats();
  // Every rate bearing path is quota bound, so every stale drop of the
  // window is a quota drop.
  EXPECT_GT(stats.stale_packets_dropped, 0u);
  EXPECT_GT(stats.quota_dropped_packets, 0u);
  EXPECT_EQ(stats.quota_dropped_packets, stats.stale_packets_dropped);
}

TEST(PathTransportTest, QuotaDropsAreNotCountedWhenAPathIsUnbound) {
  // Two paths, only one quota bound: the stale drops of the window are
  // not attributed to the quota - the unbound path could have carried
  // them.
  std::map<std::string, std::pair<int, int>> paths = {{"a", {4000, 20}},
                                                      {"b", {4000, 30}}};
  std::vector<SchedulerPath> scheduler_paths;
  SchedulerPath bound;
  bound.id = "a";
  bound.rate_kbps = 4000;
  SchedulerPath unbound;
  unbound.id = "b";
  unbound.rate_kbps = 4000;
  scheduler_paths.push_back(bound);
  scheduler_paths.push_back(unbound);
  PathScheduler::Config config = MakeSchedulerConfig();
  config.frame_max_age_ms = 150;
  // Same as the aging test: the connect grace is off here.
  config.aging_grace_ms = 0;
  TransportPair pair(config, paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);

  const int64_t start = pair.now_ms();
  uint16_t sequence = 0;
  for (int packet = 0; packet < 280; ++packet) {
    pair.scheduler().EnqueueRtp(
        MakeRtpPacket(sequence++, 1000, packet == 279, 1200), PacketOptions(),
        Timestamp::Millis(start));
  }
  pair.RunUntil(start + 60);
  SchedulerPath bound_cut = bound;
  bound_cut.rate_kbps = 2000;
  bound_cut.quota_bound = true;
  pair.scheduler().SetPaths({bound_cut, unbound});
  pair.RunUntil(start + 400);

  EXPECT_GT(pair.scheduler().stats().stale_packets_dropped, 0u);
  EXPECT_EQ(pair.scheduler().stats().quota_dropped_packets, 0u);
}

TEST(PathTransportTest, ControlBypassesQuota) {
  // Control traffic never waits behind a quota bound path's media: the
  // frame health feedback rides it, so it must keep flowing even when the
  // quota starves the path.
  std::map<std::string, std::pair<int, int>> paths = {{"a", {2000, 20}}};
  std::vector<SchedulerPath> scheduler_paths;
  SchedulerPath path;
  path.id = "a";
  path.rate_kbps = 2000;
  path.quota_bound = true;
  scheduler_paths.push_back(path);
  TransportPair pair(MakeSchedulerConfig(), paths);
  pair.scheduler().SetPaths(scheduler_paths);
  pair.scheduler().SetErasureLoss(0.02);

  const int64_t start = pair.now_ms();
  uint16_t sequence = 0;
  for (int packet = 0; packet < 330; ++packet) {
    pair.scheduler().EnqueueRtp(
        MakeRtpPacket(sequence++, 0, packet == 329, 1200), PacketOptions(),
        Timestamp::Millis(start));
  }
  const uint8_t rtcp[40] = {};
  pair.scheduler().EnqueueRtcp(rtcp, Timestamp::Millis(start));
  EXPECT_EQ(pair.scheduler().SendRedundant(PathFrameType::kInput, rtcp), 1u);
  EXPECT_GT(pair.scheduler().stats().control_bytes, 0u);
  EXPECT_GT(pair.network().sent_packets("a"), 0u);
  EXPECT_EQ(pair.rtp_sent(), 0u);
  // Nothing left the scheduler as media: the quota bound flag changes no
  // shaping behavior of its own - the clamp lives in the controller.
  EXPECT_EQ(pair.scheduler().stats().media_packets, 0u);
}

// ---------------------------------------------------------------------------
// Lease contract
// ---------------------------------------------------------------------------

LeaseResponse ValidLease() {
  LeaseResponse lease;
  lease.lease_id = "lease-1";
  lease.ttl_ms = 60000;
  LeasedPath relay;
  relay.path_id = "relay-07";
  relay.kind = LeasePathKind::kRelay;
  relay.endpoint = "1.2.3.4:3478";
  relay.quota_kbps = 4000;
  relay.ttl_ms = 60000;
  lease.paths.push_back(relay);
  LeasedPath direct;
  direct.path_id = "direct";
  direct.kind = LeasePathKind::kDirect;
  direct.quota_kbps = 8000;
  direct.ttl_ms = 60000;
  lease.paths.push_back(direct);
  return lease;
}

TEST(LeaseTypesTest, RoundTripAndValidate) {
  // The contract types carry a relative TTL and a per path quota; a valid
  // lease validates, and every degenerate shape the design names is
  // rejected (the JSON encoding lives with the HTTP binding outside the
  // module, so validation is the module's contract surface).
  EXPECT_EQ(ValidateLeaseResponse(ValidLease()), LeaseValidity::kValid);

  LeaseResponse lease = ValidLease();
  lease.paths.clear();
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kEmptyPathList);

  lease = ValidLease();
  lease.ttl_ms = 0;
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kBadTtl);
  lease.ttl_ms = 60000;
  lease.lease_id.clear();
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kBadTtl);

  lease = ValidLease();
  lease.paths[0].path_id.clear();
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kEmptyPathId);

  lease = ValidLease();
  lease.paths[0].kind = static_cast<LeasePathKind>(99);
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kUnknownKind);

  lease = ValidLease();
  lease.paths[0].quota_kbps = -1;
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kNegativeQuota);

  lease = ValidLease();
  lease.paths[1].path_id = lease.paths[0].path_id;
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kDuplicatePathId);

  // Every quota zero: honored strictly the lease would stand between the
  // caller's candidates and their media.
  lease = ValidLease();
  for (LeasedPath& path : lease.paths) {
    path.quota_kbps = 0;
  }
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kAllZeroQuota);

  // A zero quota on one path is the same rejection (T1-U3): a lease never
  // carries a zero quota - 0 is the session's "unconfigured" meaning, and
  // a lease that wants a path silenced retires it instead. Honoring the
  // zero would uncap the path the lease meant to bound.
  lease = ValidLease();
  lease.paths[0].quota_kbps = 0;
  EXPECT_EQ(ValidateLeaseResponse(lease), LeaseValidity::kAllZeroQuota);
}

TEST(LeaseTypesTest, EvictionReasonMapping) {
  // Every reason string the controller writes maps onto the contract.
  EXPECT_EQ(EvictionCauseFromString("rtt diverged from stable set"),
            EvictionCause::kRttDiverged);
  EXPECT_EQ(EvictionCauseFromString("jitter above limit"),
            EvictionCause::kRttDiverged);
  EXPECT_EQ(EvictionCauseFromString("loss diverged from stable set"),
            EvictionCause::kLossDiverged);
  EXPECT_EQ(EvictionCauseFromString("sustained overload below 2 Mbps"),
            EvictionCause::kOveruse);
  EXPECT_EQ(EvictionCauseFromString("bandwidth left 2-10 Mbps"),
            EvictionCause::kDegraded);
  EXPECT_EQ(EvictionCauseFromString("feedback lost"),
            EvictionCause::kUnreachable);
  EXPECT_EQ(EvictionCauseFromString("something new"), EvictionCause::kNone);

  EXPECT_STREQ(EvictionCauseToString(EvictionCause::kRttDiverged),
               "rtt_diverged");
  EXPECT_STREQ(EvictionCauseToString(EvictionCause::kLossDiverged),
               "loss_diverged");
  EXPECT_STREQ(EvictionCauseToString(EvictionCause::kOveruse), "overuse");
  EXPECT_STREQ(EvictionCauseToString(EvictionCause::kDegraded), "degraded");
  EXPECT_STREQ(EvictionCauseToString(EvictionCause::kUnreachable),
               "unreachable");
  EXPECT_STREQ(EvictionCauseToString(EvictionCause::kNone), "");
}

// ---------------------------------------------------------------------------
// Fake lease server
// ---------------------------------------------------------------------------

TEST(FakeLeaseServerTest, ScriptedFailures) {
  FakeLeaseServer server;
  LeaseCallResult unavailable;
  unavailable.code = LeaseCallResult::Code::kUnavailable;
  LeaseCallResult server_error;
  server_error.code = LeaseCallResult::Code::kServerError;
  LeaseCallResult timeout;
  timeout.code = LeaseCallResult::Code::kTimeout;
  LeaseCallResult malformed;
  malformed.code = LeaseCallResult::Code::kMalformed;
  server.EnqueueResult(unavailable);
  server.EnqueueResult(server_error);
  server.EnqueueResult(timeout);
  server.EnqueueResult(malformed);
  server.SetLease(ValidLease());

  EXPECT_EQ(server.RequestLease(LeaseRequest{}).code,
            LeaseCallResult::Code::kUnavailable);
  EXPECT_EQ(server.RenewLease("lease-1").code,
            LeaseCallResult::Code::kServerError);
  UsageReport report;
  report.lease_id = "lease-1";
  EXPECT_EQ(server.ReportUsage(report).code,
            LeaseCallResult::Code::kTimeout);
  EXPECT_EQ(server.ReportUsage(report).code,
            LeaseCallResult::Code::kMalformed);
  // The script ran out: the default answers kOk with the set lease.
  const LeaseCallResult ok = server.RequestLease(LeaseRequest{});
  EXPECT_EQ(ok.code, LeaseCallResult::Code::kOk);
  EXPECT_EQ(ok.lease.lease_id, "lease-1");
  EXPECT_EQ(ok.lease.paths.size(), 2u);

  server.ReleaseLease("lease-1");
  EXPECT_EQ(server.releases().size(), 1u);
  EXPECT_EQ(server.releases()[0], "lease-1");
  EXPECT_EQ(server.requests().size(), 2u);
  EXPECT_EQ(server.renewals().size(), 1u);
  EXPECT_EQ(server.usage_reports().size(), 2u);
}

TEST(FakeLeaseServerTest, ScriptedOkOverridesTheDefaultLease) {
  FakeLeaseServer server;
  LeaseResponse scripted;
  scripted.lease_id = "scripted";
  scripted.ttl_ms = 1000;
  LeasedPath path;
  path.path_id = "p";
  path.quota_kbps = 100;
  scripted.paths.push_back(path);
  LeaseCallResult ok;
  ok.code = LeaseCallResult::Code::kOk;
  ok.lease = scripted;
  server.EnqueueResult(ok);
  server.SetLease(ValidLease());
  const LeaseCallResult result = server.RequestLease(LeaseRequest{});
  ASSERT_EQ(result.code, LeaseCallResult::Code::kOk);
  EXPECT_EQ(result.lease.lease_id, "scripted");
  EXPECT_EQ(result.lease.paths.size(), 1u);
}

// ---------------------------------------------------------------------------
// Lease client state machine
// ---------------------------------------------------------------------------

class RecordingHandler : public LeaseHandler {
 public:
  bool OnLease(const LeaseResponse& lease, Timestamp now) override {
    leases.emplace_back(lease.lease_id, now.ms());
    // The pool validates before it applies; the client degrades when the
    // handler says no.
    return accept_leases && ValidateLeaseResponse(lease) == LeaseValidity::kValid;
  }
  void OnLeaseExpired(Timestamp now) override {
    expirations.push_back(now.ms());
  }
  std::optional<UsageReport> OnUsageDue(int64_t window_ms,
                                        Timestamp now) override {
    usage_due.push_back({window_ms, now.ms()});
    UsageReport report;
    report.window_ms = window_ms;
    report.quota_dropped_packets = ++built;
    return report;
  }

  std::vector<std::pair<std::string, int64_t>> leases;
  std::vector<int64_t> expirations;
  std::vector<std::pair<int64_t, int64_t>> usage_due;
  uint64_t built = 0;
  bool accept_leases = true;
};

class LeaseClientTest : public ::testing::Test {
 protected:
  LeaseClientTest() {
    config_.client_session_uuid = "uuid-1";
    config_.jitter_seed = 7;
    Rebuild();
  }

  // Scripts the next request to succeed with the given lease, then hands
  // everything that follows to `fallback`.
  void GrantLeaseThen(const LeaseResponse& lease, LeaseCallResult fallback) {
    server.SetLease(lease);
    LeaseCallResult ok;
    ok.code = LeaseCallResult::Code::kOk;
    server.EnqueueResult(ok);
    server.SetDefaultResult(fallback);
  }

  void Rebuild() {
    handler = std::make_unique<RecordingHandler>();
    client = std::make_unique<LeaseClient>(config_, &server, handler.get());
  }

  LeaseClientConfig config_;
  FakeLeaseServer server;
  std::unique_ptr<RecordingHandler> handler;
  std::unique_ptr<LeaseClient> client;
};

TEST_F(LeaseClientTest, RenewsAtEightyPercent) {
  // Default kOk with the lease body: the request and both renewals
  // succeed (renewals may return adjusted quotas; here they renew it).
  server.SetLease(ValidLease());
  LeaseCallResult ok;
  ok.code = LeaseCallResult::Code::kOk;
  server.EnqueueResult(ok);
  client->Start(Timestamp::Millis(0));
  client->Tick(Timestamp::Millis(0));
  ASSERT_TRUE(client->has_lease());
  ASSERT_EQ(server.requests().size(), 1u);
  EXPECT_EQ(handler->leases.size(), 1u);
  EXPECT_EQ(handler->usage_due.size(), 0u);

  // Renewal fires inside the TTL at 80% of it - on the caller's clock,
  // never on the server's absolute stamp.
  client->Tick(Timestamp::Millis(47999));
  EXPECT_EQ(server.renewals().size(), 0u);
  client->Tick(Timestamp::Millis(48000));
  ASSERT_EQ(server.renewals().size(), 1u);
  EXPECT_EQ(server.renewals()[0], "lease-1");
  EXPECT_EQ(handler->leases.size(), 2u);
  // The renewed lease restarts the cycle from the renewal.
  client->Tick(Timestamp::Millis(48000 + 47999));
  EXPECT_EQ(server.renewals().size(), 1u);
  client->Tick(Timestamp::Millis(48000 + 48000));
  EXPECT_EQ(server.renewals().size(), 2u);
}

TEST_F(LeaseClientTest, BacksOffOnUnreachable) {
  LeaseCallResult down;
  down.code = LeaseCallResult::Code::kUnavailable;
  server.SetDefaultResult(down);
  client->Start(Timestamp::Millis(0));
  client->Tick(Timestamp::Millis(0));
  EXPECT_FALSE(client->has_lease());
  EXPECT_EQ(server.requests().size(), 1u);
  ASSERT_TRUE(client->next_attempt_at().has_value());
  const Timestamp first_retry = *client->next_attempt_at();
  // Exponential in the failures with +-25% jitter: the first retry sits
  // in [750, 1250) ms, the second in [1500, 2500) after it - always
  // further out.
  EXPECT_GE(first_retry.ms(), 750);
  EXPECT_LE(first_retry.ms(), 1250);
  client->Tick(Timestamp::Millis(700));
  EXPECT_EQ(server.requests().size(), 1u) << "tick before the backoff ran";
  client->Tick(first_retry);
  EXPECT_EQ(server.requests().size(), 2u);
  const Timestamp second_retry = *client->next_attempt_at();
  EXPECT_GE(second_retry.ms(), first_retry.ms() + 1500);
  EXPECT_LT(second_retry.ms(), first_retry.ms() + 2500);
  // No lease means no quota and no change to the session: nothing was
  // applied.
  EXPECT_TRUE(handler->leases.empty());
  EXPECT_TRUE(handler->expirations.empty());
}

TEST_F(LeaseClientTest, CachesUsageOn500AndRetries) {
  LeaseCallResult server_error;
  server_error.code = LeaseCallResult::Code::kServerError;
  GrantLeaseThen(ValidLease(), server_error);
  client->Start(Timestamp::Millis(0));
  client->Tick(Timestamp::Millis(0));
  ASSERT_TRUE(client->has_lease());

  // Three windows fail: the samples are cached, media keeps flowing, the
  // lease stays.
  client->Tick(Timestamp::Millis(10000));
  client->Tick(Timestamp::Millis(20000));
  client->Tick(Timestamp::Millis(30000));
  EXPECT_TRUE(client->has_lease());
  EXPECT_EQ(handler->usage_due.size(), 3u);
  EXPECT_EQ(server.usage_reports().size(), 3u);
  EXPECT_EQ(client->usage_cache_size(), 3u);

  // The server answers again: the backlog is flushed, oldest first, and
  // every report goes out under the lease it was built for.
  LeaseCallResult ok;
  ok.code = LeaseCallResult::Code::kOk;
  server.SetDefaultResult(ok);
  client->Tick(Timestamp::Millis(40000));
  EXPECT_TRUE(client->has_lease());
  EXPECT_EQ(client->usage_cache_size(), 0u);
  EXPECT_EQ(server.usage_reports().size(), 7u);
  EXPECT_EQ(server.usage_reports()[3].quota_dropped_packets, 1u);
  EXPECT_EQ(server.usage_reports()[6].quota_dropped_packets, 4u);
  for (const UsageReport& sent : server.usage_reports()) {
    EXPECT_EQ(sent.lease_id, "lease-1");
  }
}

TEST_F(LeaseClientTest, UsageCacheIsBounded) {
  config_.usage_cache_limit = 3;
  Rebuild();
  LeaseCallResult server_error;
  server_error.code = LeaseCallResult::Code::kServerError;
  GrantLeaseThen(ValidLease(), server_error);
  client->Start(Timestamp::Millis(0));
  client->Tick(Timestamp::Millis(0));
  // Five windows before the lease's TTL ends (an expiry would clear the
  // cache by design); the oldest samples fall off at the limit.
  for (int i = 1; i <= 5; ++i) {
    client->Tick(Timestamp::Millis(i * 10000));
  }
  EXPECT_EQ(client->usage_cache_size(), 3u);
  EXPECT_TRUE(client->has_lease());
}

TEST_F(LeaseClientTest, ReRequestsAfter404) {
  LeaseCallResult not_found;
  not_found.code = LeaseCallResult::Code::kNotFound;
  GrantLeaseThen(ValidLease(), not_found);
  client->Start(Timestamp::Millis(0));
  client->Tick(Timestamp::Millis(0));
  ASSERT_TRUE(client->has_lease());

  client->Tick(Timestamp::Millis(10000));
  // The lease is gone: its paths are retired, the cache is dropped, and a
  // new lease is requested - never a retry into the dead one.
  EXPECT_FALSE(client->has_lease());
  EXPECT_EQ(handler->expirations.size(), 1u);
  EXPECT_EQ(client->usage_cache_size(), 0u);
  client->Tick(Timestamp::Millis(10001));
  EXPECT_EQ(server.requests().size(), 2u);
  EXPECT_EQ(server.renewals().size(), 0u);
}

TEST_F(LeaseClientTest, ExpiresAndRetiresAfterUnrenewedTtl) {
  LeaseCallResult down;
  down.code = LeaseCallResult::Code::kUnavailable;
  GrantLeaseThen(ValidLease(), down);
  client->Start(Timestamp::Millis(0));
  client->Tick(Timestamp::Millis(0));
  ASSERT_TRUE(client->has_lease());

  // Renewals fail from 80% of the TTL on; the paths are kept until the
  // TTL ends, then retired once and the client goes back to requesting.
  client->Tick(Timestamp::Millis(48000));
  EXPECT_TRUE(client->has_lease());
  client->Tick(Timestamp::Millis(55000));
  EXPECT_TRUE(handler->expirations.empty())
      << "paths retired before the TTL ended";
  client->Tick(Timestamp::Millis(60000));
  EXPECT_FALSE(client->has_lease());
  ASSERT_EQ(handler->expirations.size(), 1u);
  EXPECT_EQ(handler->expirations[0], 60000);
  client->Tick(Timestamp::Millis(60000));
  EXPECT_EQ(server.requests().size(), 2u);
}

TEST_F(LeaseClientTest, ReleasesOnStopWithoutBlocking) {
  GrantLeaseThen(ValidLease(), LeaseCallResult{});
  client->Start(Timestamp::Millis(0));
  client->Tick(Timestamp::Millis(0));
  ASSERT_TRUE(client->has_lease());

  // Stop returns at once - the release is fire and forget, the server
  // recovers an unreleased lease by its TTL.
  client->Stop(Timestamp::Millis(1000));
  EXPECT_FALSE(client->has_lease());
  ASSERT_EQ(server.releases().size(), 1u);
  EXPECT_EQ(server.releases()[0], "lease-1");
  // A second stop does not release again.
  client->Stop(Timestamp::Millis(1001));
  EXPECT_EQ(server.releases().size(), 1u);
  // And nothing is pending afterwards.
  client->Tick(Timestamp::Millis(60000));
  EXPECT_EQ(server.requests().size(), 1u);
  EXPECT_TRUE(handler->expirations.empty());
}

TEST_F(LeaseClientTest, DegenerateLeaseDegradesWithoutQuota) {
  // The server answers kOk with an unusable lease: the handler rejects
  // it, the client does not hold a lease and backs off - the caller's
  // candidates carry the media.
  LeaseResponse empty = ValidLease();
  empty.paths.clear();
  server.SetLease(empty);
  client->Start(Timestamp::Millis(0));
  client->Tick(Timestamp::Millis(0));
  EXPECT_FALSE(client->has_lease());
  EXPECT_EQ(handler->leases.size(), 1u);
  EXPECT_EQ(handler->expirations.size(), 0u);
  ASSERT_TRUE(client->next_attempt_at().has_value());
  EXPECT_GT(client->next_attempt_at()->ms(), 0);
}

// ---------------------------------------------------------------------------
// Path pool
// ---------------------------------------------------------------------------

class RecordingPoolSink : public PathPool::Sink {
 public:
  bool HasPath(const std::string& path_id) const override {
    return caller_paths.count(path_id) > 0;
  }
  void AddLeasedCandidate(const LeasedPath& path) override {
    added.push_back({path.path_id, path.quota_kbps});
  }
  void ReviveLeasedCandidate(const LeasedPath& path) override {
    revived.push_back({path.path_id, path.quota_kbps});
  }
  void SetPathQuota(const std::string& path_id, int quota_kbps) override {
    quotas[path_id] = quota_kbps;
  }
  void SetTotalQuotaKbps(int quota_kbps) override { total_quota = quota_kbps; }
  void RetirePath(const std::string& path_id) override {
    retired.push_back(path_id);
  }
  std::optional<UsageReport> CollectUsage(int64_t window_ms) override {
    collected_usage.push_back(window_ms);
    UsageReport report;
    report.window_ms = window_ms;
    return report;
  }

  std::set<std::string> caller_paths;
  std::vector<std::pair<std::string, int>> added;
  std::vector<std::pair<std::string, int>> revived;
  std::map<std::string, int> quotas;
  int total_quota = 0;
  std::vector<std::string> retired;
  std::vector<int64_t> collected_usage;
};

class PathPoolTest : public ::testing::Test {
 protected:
  void Rebuild() {
    sink = std::make_unique<RecordingPoolSink>();
    pool = std::make_unique<PathPool>(PathPool::Config{.bind = bind},
                                      sink.get());
  }

  std::function<bool(const LeasedPath&)> bind;
  std::unique_ptr<RecordingPoolSink> sink;
  std::unique_ptr<PathPool> pool;
};

TEST_F(PathPoolTest, AppliesLeaseAndInjectsCandidates) {
  Rebuild();
  const Timestamp t0 = Timestamp::Millis(1000);
  EXPECT_TRUE(pool->OnLease(ValidLease(), t0));
  ASSERT_EQ(sink->added.size(), 2u);
  EXPECT_EQ(sink->added[0].first, "relay-07");
  EXPECT_EQ(sink->added[0].second, 4000);
  EXPECT_EQ(sink->added[1].first, "direct");
  EXPECT_EQ(sink->added[1].second, 8000);
  EXPECT_TRUE(pool->has_lease());

  // The same lease renewed: nothing is re-added (the controller asserts
  // candidate uniqueness), only the quotas are restated.
  EXPECT_TRUE(pool->OnLease(ValidLease(), t0 + TimeDelta::Millis(48000)));
  EXPECT_EQ(sink->added.size(), 2u);
  EXPECT_TRUE(sink->retired.empty());
}

TEST_F(PathPoolTest, RenewalAdjustsQuotasAndTotal) {
  Rebuild();
  LeaseResponse lease = ValidLease();
  lease.total_quota_kbps = 9000;
  const Timestamp t0 = Timestamp::Millis(0);
  ASSERT_TRUE(pool->OnLease(lease, t0));
  EXPECT_EQ(sink->total_quota, 9000);

  // The renewal moves a quota and drops the total: the session follows.
  LeaseResponse renewed = ValidLease();
  renewed.paths[0].quota_kbps = 2000;
  ASSERT_TRUE(pool->OnLease(renewed, t0 + TimeDelta::Millis(48000)));
  EXPECT_EQ(sink->quotas.at("relay-07"), 2000);
  EXPECT_EQ(sink->quotas.count("direct"), 0u) << "unchanged quota restated";
  EXPECT_EQ(sink->total_quota, 0);
}

TEST_F(PathPoolTest, RejectsDegenerateAndCollidingLeases) {
  Rebuild();
  const Timestamp t0 = Timestamp::Millis(0);
  LeaseResponse empty = ValidLease();
  empty.paths.clear();
  EXPECT_FALSE(pool->OnLease(empty, t0));
  EXPECT_TRUE(sink->added.empty());

  LeaseResponse zero = ValidLease();
  for (LeasedPath& path : zero.paths) {
    path.quota_kbps = 0;
  }
  EXPECT_FALSE(pool->OnLease(zero, t0));

  LeaseResponse duplicate = ValidLease();
  duplicate.paths[1].path_id = duplicate.paths[0].path_id;
  EXPECT_FALSE(pool->OnLease(duplicate, t0));

  // A leased id that collides with a candidate the caller added would
  // route media into the wrong transport: the lease is rejected whole.
  sink->caller_paths.insert("relay-07");
  EXPECT_FALSE(pool->OnLease(ValidLease(), t0));
  EXPECT_TRUE(sink->added.empty());
  EXPECT_TRUE(sink->retired.empty());
}

TEST_F(PathPoolTest, UnbindableEndpointIsSkippedNotFatal) {
  bind = [](const LeasedPath& path) { return path.path_id != "direct"; };
  Rebuild();
  const Timestamp t0 = Timestamp::Millis(0);
  EXPECT_TRUE(pool->OnLease(ValidLease(), t0));
  ASSERT_EQ(sink->added.size(), 1u);
  EXPECT_EQ(sink->added[0].first, "relay-07");
}

TEST_F(PathPoolTest, LeaseShrinkMigratesWithinTtl) {
  Rebuild();
  LeaseResponse first = ValidLease();  // relay-07, direct; ttl 60000.
  const Timestamp t0 = Timestamp::Millis(0);
  ASSERT_TRUE(pool->OnLease(first, t0));

  // At the renewal point the lease shrinks to relay-07 plus a new path:
  // direct keeps carrying media for the rest of the TTL it belonged to
  // (its grace), then is retired - quota 0 and retired, not deleted.
  LeaseResponse renewed;
  renewed.lease_id = "lease-2";
  renewed.ttl_ms = 60000;
  renewed.paths.push_back(first.paths[0]);
  LeasedPath extra;
  extra.path_id = "relay-09";
  extra.quota_kbps = 6000;
  extra.ttl_ms = 60000;
  renewed.paths.push_back(extra);
  const int64_t renew_at = 48000;
  ASSERT_TRUE(pool->OnLease(renewed, Timestamp::Millis(renew_at)));
  ASSERT_EQ(sink->added.size(), 3u);
  EXPECT_EQ(sink->added[2].first, "relay-09");
  EXPECT_TRUE(sink->retired.empty());
  EXPECT_FALSE(pool->leased_paths().at("direct").retired);

  pool->Tick(Timestamp::Millis(renew_at + 10000));
  EXPECT_TRUE(sink->retired.empty())
      << "retired before the grace (= remaining TTL) ended";
  pool->Tick(Timestamp::Millis(60000));
  ASSERT_EQ(sink->retired.size(), 1u);
  EXPECT_EQ(sink->retired[0], "direct");
  EXPECT_TRUE(pool->leased_paths().at("direct").retired);
  EXPECT_EQ(pool->leased_paths().at("direct").quota_kbps, 0);
}

TEST_F(PathPoolTest, LeaseExpiryRetiresEverythingItBrought) {
  Rebuild();
  const Timestamp t0 = Timestamp::Millis(0);
  ASSERT_TRUE(pool->OnLease(ValidLease(), t0));
  pool->OnLeaseExpired(Timestamp::Millis(60000));
  ASSERT_EQ(sink->retired.size(), 2u);
  EXPECT_NE(std::find(sink->retired.begin(), sink->retired.end(), "relay-07"),
            sink->retired.end());
  EXPECT_NE(std::find(sink->retired.begin(), sink->retired.end(), "direct"),
            sink->retired.end());
  EXPECT_FALSE(pool->has_lease());
}

TEST_F(PathPoolTest, RetiredPathComesBackInANewLease) {
  Rebuild();
  const Timestamp t0 = Timestamp::Millis(0);
  ASSERT_TRUE(pool->OnLease(ValidLease(), t0));
  pool->OnLeaseExpired(Timestamp::Millis(60000));
  ASSERT_EQ(sink->retired.size(), 2u);

  // The server hands the same pipes out again: they are revived (clear
  // the retired flag, restate the quota, start over), not re-added.
  ASSERT_TRUE(pool->OnLease(ValidLease(), Timestamp::Millis(70000)));
  EXPECT_EQ(sink->added.size(), 2u) << "the same ids were re-added";
  ASSERT_EQ(sink->revived.size(), 2u);
  EXPECT_EQ(sink->revived[0].first, "relay-07");
  EXPECT_EQ(sink->revived[0].second, 4000);
  EXPECT_EQ(sink->revived[1].first, "direct");
}

TEST_F(PathPoolTest, UsageIsBuiltByTheSessionSink) {
  Rebuild();
  pool->OnUsageDue(10000, Timestamp::Millis(10000));
  ASSERT_EQ(sink->collected_usage.size(), 1u);
  EXPECT_EQ(sink->collected_usage[0], 10000);
}

// ---------------------------------------------------------------------------
// Usage windows
// ---------------------------------------------------------------------------

TEST(UsageReportTest, WindowsDiffCumulativeCounters) {
  UsageTracker tracker;
  std::vector<UsageCounters> current;

  UsageCounters a;
  a.path_id = "a";
  a.tx_bytes = 1000;
  a.rx_bytes = 2000;
  a.report_expected = 100;
  a.report_received = 90;  // 10 lost outbound.
  current.push_back(a);

  UsageReport window = tracker.TakeWindow(10000, current, 0);
  EXPECT_EQ(window.window_ms, 10000);
  ASSERT_EQ(window.paths.size(), 1u);
  EXPECT_EQ(window.paths[0].path_id, "a");
  EXPECT_EQ(window.paths[0].tx_bytes, 1000u);
  EXPECT_EQ(window.paths[0].rx_bytes, 2000u);
  EXPECT_EQ(window.paths[0].expected_packets, 100u);
  EXPECT_EQ(window.paths[0].lost_packets, 10u);
  EXPECT_EQ(window.paths[0].evicted_reason, EvictionCause::kNone);

  // A second window reports only the delta. Evictions are cumulative
  // counters too: an advance of one is the window's eviction.
  a.tx_bytes = 3000;
  a.rx_bytes = 4500;
  a.report_expected = 250;
  a.report_received = 225;  // 15 lost in the window (135 received of 150).
  a.evictions = 1;
  a.eviction_reason = "loss diverged from stable set";
  current[0] = a;
  window = tracker.TakeWindow(10000, current, 4);
  ASSERT_EQ(window.paths.size(), 1u);
  EXPECT_EQ(window.paths[0].tx_bytes, 2000u);
  EXPECT_EQ(window.paths[0].rx_bytes, 2500u);
  EXPECT_EQ(window.paths[0].expected_packets, 150u);
  EXPECT_EQ(window.paths[0].lost_packets, 15u);
  EXPECT_EQ(window.paths[0].evicted_reason, EvictionCause::kLossDiverged);
  EXPECT_EQ(window.quota_dropped_packets, 4u);

  // A third window without a new eviction reports none.
  current[0] = a;
  window = tracker.TakeWindow(10000, current, 6);
  EXPECT_EQ(window.paths[0].evicted_reason, EvictionCause::kNone);
  EXPECT_EQ(window.quota_dropped_packets, 2u);
}

TEST(UsageReportTest, PeerRestartRebaselinesTheWindow) {
  UsageTracker tracker;
  std::vector<UsageCounters> current;
  UsageCounters a;
  a.path_id = "a";
  a.report_expected = 100;
  a.report_received = 90;
  current.push_back(a);
  tracker.TakeWindow(10000, current, 0);

  // The peer restarted its accounting: the cumulative counters went
  // backwards. The window reports nothing instead of a wrong spike.
  a.report_expected = 30;
  a.report_received = 28;
  current[0] = a;
  UsageReport window = tracker.TakeWindow(10000, current, 0);
  EXPECT_EQ(window.paths[0].expected_packets, 0u);
  EXPECT_EQ(window.paths[0].lost_packets, 0u);

  // And the next window diffs from the re-baselined counters: 50 expected,
  // 45 received, 5 lost.
  a.report_expected = 80;
  a.report_received = 73;
  current[0] = a;
  window = tracker.TakeWindow(10000, current, 0);
  EXPECT_EQ(window.paths[0].expected_packets, 50u);
  EXPECT_EQ(window.paths[0].lost_packets, 5u);
}

TEST(UsageReportTest, WindowsAreWellFormedWhileTheServerIsDown) {
  // The session keeps building windows whatever the server does with
  // them (the client caches them); the deltas stay exact across an
  // outage of any length.
  UsageTracker tracker;
  std::vector<UsageCounters> current;
  UsageCounters a;
  a.path_id = "a";
  current.push_back(a);
  for (int i = 0; i < 10; ++i) {
    a.tx_bytes += 100;
    current[0] = a;
    UsageReport window = tracker.TakeWindow(10000, current, 0);
    ASSERT_EQ(window.paths.size(), 1u);
    EXPECT_EQ(window.paths[0].tx_bytes, 100u);
  }
}

// ---------------------------------------------------------------------------
// Session seams
// ---------------------------------------------------------------------------

constexpr uint32_t kPeerSessionId = 2;

// Builds one wire frame of the multipath protocol for `OnDatagram`.
Buffer MakeWireFrame(PathFrameType type,
                     uint16_t path_seq,
                     const Buffer& payload) {
  PathFrameHeader header;
  header.type = type;
  header.path_seq = path_seq;
  header.session_id = kPeerSessionId;
  Buffer frame;
  WritePathFrameHeader(header, payload, &frame);
  return frame;
}

class MultipathSessionTest : public ::testing::Test {
 protected:
  MultipathSessionTest() : queue_("multipath_session_test") {}

  // `link` defaults to the accepting link; the usage and control plane
  // tests pass a link that stands in for the network instead.
  void CreateSession(PathLink* link = nullptr, int start_fps = 30) {
    queue_.SendTask([this, link, start_fps] {
      MultipathSessionConfig config;
      config.name = "test";
      config.session_id = 1;
      config.clock = &clock_;
      config.queue = queue_.Get();
      config.field_trials = &field_trials_;
      config.link = link != nullptr ? link : &link_;
      config.controller.quality.start_fps = start_fps;
      // Media the tests push through `SendRtp` (the transport the Call
      // uses) has to match what the scheduler strips and protects.
      config.send_media_payload_type = kTestMediaPayloadType;
      config.send_rtx_payload_type = kTestRtxPayloadType;
      config.send_media_ssrc = kTestSsrc;
      session = std::make_unique<MultipathSession>(std::move(config));
    });
  }

  void DestroySession() {
    if (session) {
      queue_.SendTask([this] { session.reset(); });
    }
  }

  // Tells the session that a peer exists on `path_id` (it learns the
  // peer's session id from a handshake frame).
  void SeedPeer(const std::string& path_id) {
    HandshakeMessage handshake;
    handshake.session_epoch_us = 99;
    handshake.step = 0;
    handshake.total_steps = 4;
    Buffer payload;
    WriteHandshake(handshake, &payload);
    queue_.SendTask([this, path_id, frame = MakeWireFrame(
                                           PathFrameType::kHandshake, 1,
                                           payload)]() mutable {
      session->OnDatagram(path_id, frame);
    });
  }

  // Feeds the peer's receive report for `path_id` over the wire.
  void FeedPeerReport(const std::string& path_id,
                      uint32_t expected,
                      uint32_t received,
                      uint64_t received_bytes,
                      uint64_t probe_bytes) {
    PathReportMessage report;
    report.first_seq = 1;
    report.expected = expected;
    report.received = received;
    report.received_bytes = received_bytes;
    report.probe_bytes = probe_bytes;
    report.report_time_us = static_cast<uint64_t>(
                                clock_.CurrentTime().ms()) * 1000;
    Buffer payload;
    WriteReport(report, &payload);
    const uint16_t seq = next_seq_++;
    queue_.SendTask([this, path_id,
                     frame = MakeWireFrame(PathFrameType::kReport, seq,
                                           payload)]() mutable {
      session->OnDatagram(path_id, frame);
    });
  }

  uint16_t next_seq_ = 2;  // 1 is the seed handshake's sequence.
  FieldTrials field_trials_ = CreateTestFieldTrials();
  SimulatedClock clock_{Timestamp::Millis(0)};
  webrtc::TaskQueueForTest queue_;

  class AcceptingLink : public PathLink {
   public:
    bool SendDatagram(const std::string& path_id,
                      std::span<const uint8_t> datagram) override {
      ++sent_packets_[path_id];
      sent_bytes_[path_id] += datagram.size();
      return true;
    }
    uint64_t packets(const std::string& id) const {
      const auto it = sent_packets_.find(id);
      return it == sent_packets_.end() ? 0 : it->second;
    }

   private:
    std::map<std::string, uint64_t> sent_packets_;
    std::map<std::string, uint64_t> sent_bytes_;
  };

  // Stands in for the network at the link boundary: it counts every
  // datagram that enters it - a packet the network drops in flight has
  // still entered it - header included, and remembers the session epoch of
  // the handshakes it saw, so the test can answer them like a peer.
  class CountingNetworkLink : public PathLink {
   public:
    bool SendDatagram(const std::string& path_id,
                      std::span<const uint8_t> datagram) override {
      ++sent_packets_[path_id];
      sent_bytes_[path_id] += datagram.size();
      if (!session_epoch_us_.has_value()) {
        PathFrameHeader header;
        std::span<const uint8_t> payload;
        if (ParsePathFrameHeader(datagram, &header, &payload) &&
            header.type == PathFrameType::kHandshake) {
          HandshakeMessage message;
          if (ParseHandshake(payload, &message)) {
            session_epoch_us_ = message.session_epoch_us;
          }
        }
      }
      return true;
    }
    uint64_t packets(const std::string& id) const {
      return Count(sent_packets_, id);
    }
    uint64_t bytes(const std::string& id) const {
      return Count(sent_bytes_, id);
    }
    uint64_t session_epoch_us() const { return session_epoch_us_.value_or(0); }

   private:
    static uint64_t Count(const std::map<std::string, uint64_t>& counts,
                          const std::string& id) {
      const auto it = counts.find(id);
      return it == counts.end() ? 0 : it->second;
    }
    std::map<std::string, uint64_t> sent_packets_;
    std::map<std::string, uint64_t> sent_bytes_;
    std::optional<uint64_t> session_epoch_us_;
  };

  // ---- Driving a session over the wire ------------------------------------
  //
  // These helpers run inside a `queue_.SendTask` block, on the session
  // queue, at the simulated clock: they feed what a real peer and a real
  // Call would, so a test can walk a session through handshake, connect
  // probe, media and reports without a network.

  Buffer HandshakeAckFrame(uint8_t step, uint64_t session_epoch_us) {
    HandshakeMessage ack;
    ack.session_epoch_us = session_epoch_us;
    ack.step = step;
    ack.total_steps = 4;
    Buffer payload;
    WriteHandshake(ack, &payload);
    return MakeWireFrame(PathFrameType::kHandshakeAck, next_seq_++, payload);
  }

  Buffer PeerReportFrame(uint32_t expected,
                         uint32_t received,
                         uint64_t received_bytes,
                         uint64_t probe_bytes) {
    PathReportMessage report;
    report.first_seq = 1;
    report.expected = expected;
    report.received = received;
    report.received_bytes = received_bytes;
    report.probe_bytes = probe_bytes;
    report.report_time_us = clock_.CurrentTime().us();
    Buffer payload;
    WriteReport(report, &payload);
    return MakeWireFrame(PathFrameType::kReport, next_seq_++, payload);
  }

  // Hands one video frame of `packets` RTP packets to the session, the way
  // the Call hands encoder output to its transport.
  void SendMediaFrame(uint16_t first_sequence,
                      uint32_t timestamp,
                      int packets,
                      size_t last_packet_payload) {
    // Contiguous sequence numbers: a gap would close the erasure group
    // early and price parity as if every packet rode alone.
    for (int packet = 0; packet < packets; ++packet) {
      const bool marker = packet == packets - 1;
      session->SendRtp(MakeRtpPacket(first_sequence + packet, timestamp,
                                     marker,
                                     marker ? last_packet_payload : 1150),
                       PacketOptions());
    }
  }

  PathSnapshot SnapshotOf(const std::string& id) {
    for (const PathSnapshot& snapshot : session->GetStats().paths) {
      if (snapshot.id == id) {
        return snapshot;
      }
    }
    RTC_CHECK(false) << "no snapshot for path " << id;
    return PathSnapshot();
  }

  // The peer's cumulative probe byte counter, integrated for the connect
  // probe step that is running: the same arithmetic the controller tests
  // use, fed to the session through its wire reports. A delivered step
  // feeds its own wire bytes - the verdict reads the burst over the step's
  // own duration, the window the emitting scheduler fills at the step rate.
  void IntegrateProbe(const std::string& id, int64_t now_ms) {
    ProbeFeed& feed = probe_feeds_[id];
    const PathSnapshot snapshot = SnapshotOf(id);
    if (!snapshot.probing) {
      feed.was_probing = false;
      return;
    }
    const bool fresh_step =
        !feed.was_probing ||
        (snapshot.rate_kbps != feed.rate_kbps &&
         now_ms >= feed.step_emit_until_ms);
    if (fresh_step) {
      feed.step_start_ms = now_ms;
      feed.step_base = feed.bytes;
      ++feed.step_index;
      const PathControllerConfig controller_config;
      const int duration_ms =
          feed.step_index <
                  static_cast<int>(controller_config.connect_probe_steps.size())
              ? controller_config.connect_probe_steps[feed.step_index]
                    .duration_ms
              : controller_config.probe_duration_ms;
      feed.step_emit_until_ms = now_ms + duration_ms;
      feed.step_bytes = static_cast<uint64_t>(snapshot.rate_kbps) * 125 *
                        static_cast<uint64_t>(duration_ms) / 1000;
      feed.rate_kbps = snapshot.rate_kbps;
    }
    feed.was_probing = snapshot.probing;
    if (feed.step_start_ms >= 0) {
      const PathControllerConfig controller_config;
      const ProbeStep& step =
          feed.step_index <
                  static_cast<int>(controller_config.connect_probe_steps.size())
              ? controller_config.connect_probe_steps[feed.step_index]
              : ProbeStep{0, controller_config.probe_duration_ms};
      const int64_t since = now_ms - feed.step_start_ms - 40;
      const double t =
          std::clamp(static_cast<double>(since) /
                         std::max(1, step.duration_ms - 10),
                     0.0, 1.0);
      feed.bytes = feed.step_base +
                   static_cast<uint64_t>(feed.step_bytes * t);
    }
  }

  // What one `DriveSession` step does beyond the periodic work.
  struct DriveProfile {
    // Path the peer reports on; empty = the peer reports nothing.
    std::string report_path;
    // Loss the peer reports about what this endpoint sent on that path.
    double reported_loss = 0.0;
    // Packets per 33 ms media frame the caller pushes (0 = no media).
    int media_packets_per_frame = 0;
    // Extra work per tick: lease client, pool, control input.
    std::function<void(int64_t)> on_tick;
  };

  // Runs the session control plane to `until_ms` in 5 ms ticks, feeding
  // media every 33 ms and a peer report every 5 ms (the cadence the
  // controller tests use: a sparse report feed would read the probe ramp
  // as a slower link). `stop_when` ends the drive early.
  void DriveSession(int64_t until_ms,
                    const DriveProfile& profile,
                    const std::function<bool()>& stop_when = nullptr) {
    int64_t next_media_ms = clock_.CurrentTime().ms() + 33;
    int64_t next_report_ms = clock_.CurrentTime().ms() + 20;
    while (clock_.CurrentTime().ms() < until_ms &&
           !(stop_when && stop_when())) {
      clock_.AdvanceTimeMilliseconds(5);
      const int64_t now_ms = clock_.CurrentTime().ms();
      if (profile.media_packets_per_frame > 0 && now_ms >= next_media_ms) {
        SendMediaFrame(next_media_sequence_, next_media_timestamp_,
                       profile.media_packets_per_frame, 400);
        next_media_sequence_ += profile.media_packets_per_frame;
        ++next_media_timestamp_;
        next_media_ms += 33;
      }
      // The peer's probe counter moves on every tick, not only when a
      // report is due: the probe verdicts read it between report times.
      if (!profile.report_path.empty()) {
        IntegrateProbe(profile.report_path, now_ms);
      }
      if (!profile.report_path.empty() && now_ms >= next_report_ms) {
        report_expected_ += 20;
        report_received_ +=
            static_cast<uint64_t>(20 * (1.0 - profile.reported_loss));
        report_bytes_ += static_cast<uint64_t>(2400 * 125 * 5 / 1000);
        session->OnDatagram(
            profile.report_path,
            PeerReportFrame(report_expected_, report_received_, report_bytes_,
                            probe_feeds_[profile.report_path].bytes));
        next_report_ms += 5;
      }
      if (profile.on_tick) {
        profile.on_tick(now_ms);
      }
      session->TickForTest();
    }
  }

  // Brings `path_id` up over the wire: completes its handshake with the
  // acks a peer sends (carrying the session epoch the session put on its
  // own handshake) and lands the connect probe steps through the reports.
  void BringUpOnWire(const std::string& path_id) {
    // The session learns the peer's session id from its handshake; until
    // then it drops everything the peer sends.
    HandshakeMessage peer_handshake;
    peer_handshake.session_epoch_us = 99;
    peer_handshake.step = 0;
    peer_handshake.total_steps = 4;
    Buffer peer_payload;
    WriteHandshake(peer_handshake, &peer_payload);
    session->OnDatagram(path_id, MakeWireFrame(PathFrameType::kHandshake,
                                               next_seq_++, peer_payload));
    for (uint8_t step = 0; step < 4; ++step) {
      session->OnDatagram(
          path_id, HandshakeAckFrame(step, network_link_.session_epoch_us()));
    }
    session->TickForTest();
    const int64_t deadline_ms = clock_.CurrentTime().ms() + 2000;
    DriveSession(deadline_ms, DriveProfile{.report_path = path_id},
                 [this, path_id] { return SnapshotOf(path_id).active; });
    ASSERT_TRUE(SnapshotOf(path_id).active)
        << "the path never came up over the wire";
  }

  struct ProbeFeed {
    uint64_t bytes = 0;
    int64_t step_start_ms = -1;
    int64_t step_emit_until_ms = -1;
    uint64_t step_base = 0;
    uint64_t step_bytes = 0;
    int rate_kbps = -1;
    int step_index = -1;
    bool was_probing = false;
  };

  uint16_t next_media_sequence_ = 1;
  uint32_t next_media_timestamp_ = 1000;
  uint64_t report_expected_ = 0;
  uint64_t report_received_ = 0;
  uint64_t report_bytes_ = 0;
  std::map<std::string, ProbeFeed> probe_feeds_;

  AcceptingLink link_;
  CountingNetworkLink network_link_;
  std::unique_ptr<MultipathSession> session;
};

TEST_F(MultipathSessionTest, SetPathQuotaForwardsToController) {
  CreateSession();
  queue_.SendTask([this] {
    session->AddCandidatePath("a", false);
    session->SetPathQuota("a", 4000);
    session->SetTotalQuotaKbps(9000);
    const SessionStats stats = session->GetStats();
    ASSERT_EQ(stats.paths.size(), 1u);
    EXPECT_EQ(stats.paths[0].quota_kbps, 4000);
    EXPECT_FALSE(stats.paths[0].quota_bound());
    EXPECT_EQ(stats.media_rate_cap_kbps, 0) << "nothing active, no drain";
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, RetirePathMarksTheSnapshot) {
  CreateSession();
  queue_.SendTask([this] {
    session->AddCandidatePath("a", false);
    session->RetirePath("a");
    const SessionStats stats = session->GetStats();
    ASSERT_EQ(stats.paths.size(), 1u);
    EXPECT_TRUE(stats.paths[0].retired);
    EXPECT_EQ(stats.paths[0].phase, PathPhase::kRetired);
    EXPECT_EQ(stats.paths[0].quota_kbps, 0);
    // No handshake went out for the retired path.
    EXPECT_EQ(link_.packets("a"), 0u);
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, AddLeasedCandidateStartsItsHandshake) {
  CreateSession();
  queue_.SendTask([this] {
    session->AddCandidatePath("a", false);
    session->TickForTest();
    const uint64_t chatter_a = link_.packets("a");
    EXPECT_GT(chatter_a, 0u) << "the handshake of a should be running";
    LeasedPath leased;
    leased.path_id = "relay-07";
    leased.kind = LeasePathKind::kRelay;
    leased.quota_kbps = 4000;
    session->AddLeasedCandidate(leased);
    const SessionStats stats = session->GetStats();
    ASSERT_EQ(stats.paths.size(), 2u);
    for (const PathSnapshot& snapshot : stats.paths) {
      if (snapshot.id == "relay-07") {
        EXPECT_EQ(snapshot.quota_kbps, 4000);
        EXPECT_NE(snapshot.phase, PathPhase::kIdle)
            << "a leased path must join a running session";
      }
    }
    EXPECT_GT(link_.packets("relay-07"), 0u);
    // It is in the scheduler paths: control traffic may flow on it.
    bool in_scheduler = false;
    for (const PathWireStats& wire : stats.wire) {
      if (wire.id == "relay-07") {
        in_scheduler = true;
      }
    }
    EXPECT_TRUE(in_scheduler);
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, RetiredPathStopsControlChatter) {
  CreateSession();
  queue_.SendTask([this] {
    session->AddCandidatePath("a", false);
    session->TickForTest();
    const uint64_t chatter_before = link_.packets("a");
    EXPECT_GT(chatter_before, 0u);
    session->RetirePath("a");
    clock_.AdvanceTimeMilliseconds(500);
    session->TickForTest();
    clock_.AdvanceTimeMilliseconds(500);
    session->TickForTest();
    EXPECT_EQ(link_.packets("a"), chatter_before)
        << "a retired path kept sending";
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, CollectUsageWindowsMatchTheWire) {
  // No `Start` here on purpose: it would run the session's repeating task
  // in real time on the test queue and race the windows. CollectUsage
  // reads live state, so the datagram feed alone drives it.
  CreateSession();
  queue_.SendTask([this] {
    session->AddCandidatePath("a", false);
    SeedPeer("a");
    // Two windows of peer reports: 10 of each 100 packets lost, so the
    // outbound loss the report carries is 10 per window, exactly. The
    // report counters are cumulative - they carry everything the peer has
    // seen on this path so far - and the usage window diffs them, so each
    // window needs 100 more expected and 100 * (window) + 10 lost more.
    for (int window = 0; window < 2; ++window) {
      clock_.AdvanceTimeMilliseconds(10000);
      FeedPeerReport("a", 100 * (window + 1),
                     100 * (window + 1) - 10 * (window + 1),
                     50000u * (window + 1), 0);
      const std::optional<UsageReport> usage = session->CollectUsage(10000);
      ASSERT_TRUE(usage.has_value());
      ASSERT_EQ(usage->paths.size(), 1u);
      EXPECT_EQ(usage->paths[0].path_id, "a");
      EXPECT_EQ(usage->paths[0].expected_packets, 100u);
      EXPECT_EQ(usage->paths[0].lost_packets, 10u);
      EXPECT_EQ(usage->window_ms, 10000);
    }
  });
  DestroySession();
}

// A lease with `paths` relays at their quotas, ttl `ttl_ms`.
LeaseResponse RelayLease(const std::string& lease_id,
                         const std::vector<std::pair<std::string, int>>& paths,
                         int64_t ttl_ms = 60000) {
  LeaseResponse lease;
  lease.lease_id = lease_id;
  lease.ttl_ms = ttl_ms;
  for (const auto& [id, quota_kbps] : paths) {
    LeasedPath path;
    path.path_id = id;
    path.kind = LeasePathKind::kRelay;
    path.endpoint = "10.0.0.1:3478";
    path.quota_kbps = quota_kbps;
    path.ttl_ms = ttl_ms;
    lease.paths.push_back(path);
  }
  return lease;
}

TEST_F(MultipathSessionTest, CollectUsageTxBytesMatchTheNetworkCount) {
  // T1-U9: the sent bytes a usage window reports are the wire bytes that
  // entered the network - frame header included, and packets the network
  // then lost included, since they were sent all the same. The two
  // counters watch the same datagrams at the same boundary, so they match
  // exactly - well inside the 1% the contract asks for.
  CreateSession(&network_link_);
  queue_.SendTask([this] {
    session->AddCandidatePath("a", false);
    session->TickForTest();  // Begins control; the handshake goes out.
    BringUpOnWire("a");
    // Close the bring-up window so the compared windows are deltas of the
    // same stretch of traffic on both sides.
    const std::optional<UsageReport> bring_up_window =
        session->CollectUsage(10000);
    ASSERT_TRUE(bring_up_window.has_value());
    // The peer loses a fifth of what this endpoint sends; the network
    // counted every datagram that entered it, lost or not.
    DriveProfile profile;
    profile.report_path = "a";
    profile.reported_loss = 0.2;
    profile.media_packets_per_frame = 7;
    const std::string path = "a";
    uint64_t entered_before = network_link_.bytes(path);
    for (int window = 0; window < 2; ++window) {
      DriveSession(clock_.CurrentTime().ms() + 10000, profile);
      const std::optional<UsageReport> usage = session->CollectUsage(10000);
      ASSERT_TRUE(usage.has_value());
      ASSERT_EQ(usage->paths.size(), 1u);
      EXPECT_EQ(usage->paths[0].path_id, path);
      const uint64_t entered = network_link_.bytes(path) - entered_before;
      entered_before = network_link_.bytes(path);
      EXPECT_GT(entered, 0u);
      // Outbound loss as the peer reported it, and the bytes it cost:
      // lost packets are in `tx_bytes` because they left.
      EXPECT_GT(usage->paths[0].expected_packets, 0u);
      EXPECT_GT(usage->paths[0].lost_packets, 0u);
      EXPECT_EQ(usage->paths[0].tx_bytes, entered)
          << "usage reported " << usage->paths[0].tx_bytes
          << " wire bytes, the network counted " << entered;
    }
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, FpsLadderHoldsBeforeTheFirstPath) {
  // Before the first path comes up the usable bandwidth reads zero - a
  // famine that is not a measurement. A 60 fps session ticks without any
  // candidate: the ladder holds its start rung and records nothing.
  CreateSession(&network_link_, /*start_fps=*/60);
  queue_.SendTask([this] {
    for (int i = 0; i < 20; ++i) {
      session->TickForTest();
      DriveSession(clock_.CurrentTime().ms() + 50, {});
    }
    const SessionStats stats = session->GetStats();
    EXPECT_FALSE(stats.media_ready);
    EXPECT_EQ(stats.quality.fps, 60)
        << "the startup famine moved the framerate";
    EXPECT_TRUE(stats.fps_changes.empty())
        << "the startup famine recorded a rung";
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, TotalQuotaSettlesQualityAt720pAndHolds30Fps) {
  // T1-U14: a session level total quota of 5000 kbps clamps the drain the
  // policy sees, so the quality settles at 720p, keeps the 30 fps floor,
  // and the session runs on under the clamp without falling over.
  CreateSession(&network_link_);
  queue_.SendTask([this] {
    session->AddCandidatePath("a", false);
    session->TickForTest();
    BringUpOnWire("a");
    session->SetTotalQuotaKbps(5000);
    DriveProfile profile;
    profile.report_path = "a";
    profile.media_packets_per_frame = 7;
    DriveSession(clock_.CurrentTime().ms() + 10000, profile);
    const SessionStats settled = session->GetStats();
    EXPECT_EQ(settled.quality.resolution, VideoResolution::k720p)
        << "5000 kbps of usable bandwidth is a 720p rung";
    EXPECT_EQ(settled.quality.fps, 30)
        << "the framerate keeps its floor under the total quota";
    EXPECT_EQ(settled.quality.usable_bandwidth_kbps, 5000)
        << "the quota is the usable bandwidth, not discounted again";
    EXPECT_LE(settled.media_rate_cap_kbps, 5000);
    // And it holds: 20 more seconds of traffic neither climb back above
    // 720p nor drop the framerate below its floor.
    DriveSession(clock_.CurrentTime().ms() + 20000, profile);
    const SessionStats held = session->GetStats();
    EXPECT_EQ(held.quality.resolution, VideoResolution::k720p);
    EXPECT_EQ(held.quality.fps, 30);
    EXPECT_EQ(held.quality.usable_bandwidth_kbps, 5000);
    EXPECT_LE(held.media_rate_cap_kbps, 5000);
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, LeaseLoopRequestInjectTransportReportRelease) {
  // T1-I1: one pass over the fake server: the lease is requested, its
  // paths are injected as candidates, they carry traffic, a usage window
  // goes out under the lease, and stopping releases it. No errors on the
  // way, and the report the server received carries every leased path's
  // sent bytes.
  CreateSession(&network_link_);
  queue_.SendTask([this] {
    FakeLeaseServer server;
    server.SetLease(RelayLease("lease-i1", {{"relay-01", 4000},
                                            {"relay-02", 3000}}));
    PathPool pool(
        PathPool::Config{.bind = [](const LeasedPath&) { return true; }},
        session.get());
    LeaseClientConfig client_config;
    client_config.client_session_uuid = "uuid-i1";
    client_config.jitter_seed = 7;
    client_config.usage_interval_ms = 2000;
    LeaseClient client(client_config, &server, &pool);

    const int64_t t0 = clock_.CurrentTime().ms();
    client.Start(Timestamp::Millis(t0));
    client.Tick(Timestamp::Millis(t0));
    session->TickForTest();  // The session begins: handshakes go out.
    ASSERT_TRUE(client.has_lease());
    ASSERT_EQ(server.requests().size(), 1u);
    // The lease injected both paths and both are on the wire.
    const SessionStats granted = session->GetStats();
    ASSERT_EQ(granted.paths.size(), 2u);
    for (const PathSnapshot& snapshot : granted.paths) {
      EXPECT_EQ(snapshot.quota_kbps,
                snapshot.id == "relay-01" ? 4000 : 3000);
    }
    EXPECT_GT(network_link_.packets("relay-01"), 0u);
    EXPECT_GT(network_link_.packets("relay-02"), 0u);

    // Transport: relay-01 comes up and carries media; the control plane
    // of both paths keeps running.
    BringUpOnWire("relay-01");
    DriveProfile profile;
    profile.report_path = "relay-01";
    profile.media_packets_per_frame = 7;
    profile.on_tick = [&](int64_t now_ms) {
      client.Tick(Timestamp::Millis(now_ms));
      pool.Tick(Timestamp::Millis(now_ms));
    };
    DriveSession(clock_.CurrentTime().ms() + 2500, profile);

    // Every window the server received carries both paths' sent bytes
    // under the lease the traffic ran on.
    ASSERT_FALSE(server.usage_reports().empty());
    bool saw_relay01 = false;
    bool saw_relay02 = false;
    for (const UsageReport& report : server.usage_reports()) {
      ASSERT_EQ(report.lease_id, "lease-i1");
      for (const UsagePathReport& path : report.paths) {
        saw_relay01 |= path.path_id == "relay-01" && path.tx_bytes > 0;
        saw_relay02 |= path.path_id == "relay-02" && path.tx_bytes > 0;
      }
    }
    EXPECT_TRUE(saw_relay01);
    EXPECT_TRUE(saw_relay02);
    // Nothing failed to leave: the loop ran without errors.
    EXPECT_EQ(session->GetStats().scheduler.send_failures, 0u);

    // Teardown: the release is fire and forget, and names the lease.
    client.Stop(Timestamp::Millis(clock_.CurrentTime().ms()));
    ASSERT_EQ(server.releases().size(), 1u);
    EXPECT_EQ(server.releases()[0], "lease-i1");
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, LeaseServerOutageKeepsMediaAndRecoversTheLease) {
  // T1-I2: the lease server restarts mid call and comes back. The caller's
  // own candidate carries the traffic the whole time - the outage applies
  // no quota and retires nothing of the caller's - the leased path keeps
  // working through its grace and is retired only when the TTL is really
  // over, and once the server answers again the client holds a new lease.
  CreateSession(&network_link_);
  queue_.SendTask([this] {
    FakeLeaseServer server;
    server.SetLease(RelayLease("lease-i2", {{"relay-01", 4000}}));
    PathPool pool(
        PathPool::Config{.bind = [](const LeasedPath&) { return true; }},
        session.get());
    LeaseClient client(LeaseClientConfig{.client_session_uuid = "uuid-i2",
                                         .jitter_seed = 7},
                       &server, &pool);

    const int64_t t0 = clock_.CurrentTime().ms();
    client.Start(Timestamp::Millis(t0));
    client.Tick(Timestamp::Millis(t0));
    ASSERT_TRUE(client.has_lease());
    // The caller's own candidate - what the media rides on without a
    // control plane - joins the session.
    session->AddCandidatePath("own", false);
    session->TickForTest();
    ASSERT_GT(network_link_.packets("own"), 0u);

    DriveProfile profile;
    int64_t next_input_ms = t0;
    profile.on_tick = [&](int64_t now_ms) {
      // The control input channel is the traffic that must not stop: it
      // retries until the lease plane comes back, whatever the server does.
      if (now_ms >= next_input_ms) {
        session->SendControlInput(std::vector<uint8_t>{1, 2, 3, 4});
        next_input_ms += 100;
      }
      client.Tick(Timestamp::Millis(now_ms));
      pool.Tick(Timestamp::Millis(now_ms));
    };
    // Up to just before the renewal point the server is up: the lease
    // stands, the leased path works, the own candidate works.
    DriveSession(t0 + 47000, profile);
    EXPECT_TRUE(client.has_lease());
    const uint64_t own_before_renewal = network_link_.packets("own");

    // The server goes down. The renewal at 80% of the TTL fails on the
    // backoff; the lease keeps standing until its TTL is really over.
    LeaseCallResult down;
    down.code = LeaseCallResult::Code::kUnavailable;
    server.SetDefaultResult(down);
    DriveSession(t0 + 55000, profile);
    EXPECT_TRUE(client.has_lease()) << "the lease outlives its renewal";
    const PathSnapshot relay_mid_outage = SnapshotOf("relay-01");
    EXPECT_FALSE(relay_mid_outage.retired)
        << "the leased path was retired inside its TTL";
    // And the own candidate never stopped carrying traffic.
    const uint64_t own_mid_outage = network_link_.packets("own");
    EXPECT_GT(own_mid_outage, own_before_renewal);
    // The outage applied no quota to it.
    EXPECT_EQ(SnapshotOf("own").quota_kbps, 0);
    EXPECT_FALSE(SnapshotOf("own").retired);

    // The TTL ends unrenewed: the paths the lease brought are retired;
    // the caller's own candidate is not.
    DriveSession(t0 + 60000, profile);
    EXPECT_FALSE(client.has_lease());
    EXPECT_TRUE(SnapshotOf("relay-01").retired);
    EXPECT_EQ(SnapshotOf("relay-01").quota_kbps, 0);
    EXPECT_EQ(SnapshotOf("own").quota_kbps, 0);
    EXPECT_FALSE(SnapshotOf("own").retired);
    const uint64_t own_at_expiry = network_link_.packets("own");
    EXPECT_GT(own_at_expiry, own_mid_outage)
        << "media stopped while the lease was out";

    // The server comes back: the client asks again and holds a new lease.
    server.SetLease(RelayLease("lease-i2-2", {{"relay-01", 4000}}));
    DriveSession(t0 + 62000, profile);
    ASSERT_TRUE(client.has_lease());
    EXPECT_EQ(client.lease_id(), "lease-i2-2");
    EXPECT_EQ(server.requests().size(), 2u);
    // The leased path came back with it.
    const PathSnapshot relay_recovered = SnapshotOf("relay-01");
    EXPECT_FALSE(relay_recovered.retired);
    EXPECT_EQ(relay_recovered.quota_kbps, 4000);
    EXPECT_GT(network_link_.packets("relay-01"), 0u);
    // And the own candidate carried traffic the whole time.
    EXPECT_GT(network_link_.packets("own"), own_at_expiry);
  });
  DestroySession();
}

TEST_F(MultipathSessionTest, EvictedLeasedPathReportsTheWindowEvictionReason) {
  // T1-I3: a leased path breaks - its feedback dies - so the controller
  // evicts it, and the usage window that saw the eviction carries the
  // reason to the server.
  CreateSession(&network_link_);
  queue_.SendTask([this] {
    FakeLeaseServer server;
    server.SetLease(RelayLease("lease-i3", {{"relay-01", 4000}}));
    PathPool pool(
        PathPool::Config{.bind = [](const LeasedPath&) { return true; }},
        session.get());
    LeaseClientConfig client_config;
    client_config.client_session_uuid = "uuid-i3";
    client_config.jitter_seed = 7;
    client_config.usage_interval_ms = 2000;
    LeaseClient client(client_config, &server, &pool);

    const int64_t t0 = clock_.CurrentTime().ms();
    client.Start(Timestamp::Millis(t0));
    client.Tick(Timestamp::Millis(t0));
    ASSERT_TRUE(client.has_lease());
    session->TickForTest();
    BringUpOnWire("relay-01");

    DriveProfile alive;
    alive.report_path = "relay-01";
    alive.media_packets_per_frame = 7;
    alive.on_tick = [&](int64_t now_ms) {
      client.Tick(Timestamp::Millis(now_ms));
      pool.Tick(Timestamp::Millis(now_ms));
    };
    // One window while the path is alive: it closes the baseline the
    // eviction is counted against.
    DriveSession(t0 + 2200, alive);
    ASSERT_FALSE(server.usage_reports().empty());
    for (const UsagePathReport& path : server.usage_reports().back().paths) {
      if (path.path_id == "relay-01") {
        EXPECT_EQ(path.evicted_reason, EvictionCause::kNone);
      }
    }
    ASSERT_TRUE(SnapshotOf("relay-01").active);

    // The path breaks: no reports and no echoes come back. The controller
    // waits out the feedback timeout - plus the set-wide grace, which a
    // one path session is always in (M8-B) - and declares it dead.
    DriveProfile dead;
    dead.on_tick = alive.on_tick;
    DriveSession(t0 + 3600, dead);
    const PathSnapshot evicted = SnapshotOf("relay-01");
    EXPECT_EQ(evicted.phase, PathPhase::kFailed);
    EXPECT_EQ(evicted.evictions, 1);
    EXPECT_EQ(evicted.last_evict_reason, "feedback lost");

    // The window that saw it reports the eviction to the server.
    DriveSession(t0 + 4800, dead);
    ASSERT_GE(server.usage_reports().size(), 2u);
    bool reported = false;
    for (const UsageReport& report : server.usage_reports()) {
      for (const UsagePathReport& path : report.paths) {
        if (path.path_id == "relay-01" &&
            path.evicted_reason != EvictionCause::kNone) {
          reported = true;
          EXPECT_EQ(path.evicted_reason, EvictionCause::kUnreachable);
        }
      }
    }
    EXPECT_TRUE(reported) << "no window reported the eviction reason";
  });
  DestroySession();
}



}  // namespace
}  // namespace multipath
}  // namespace webrtc
