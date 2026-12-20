/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/path_selector.h"
#include "modules/multipath/path_stability.h"
#include "modules/multipath/quality_policy.h"
#include "modules/multipath/simulated_pipeline.h"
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

TEST(QualityPolicyTest, MovesFrom1080pToward4k) {
  std::vector<PathMetrics> low = {MakePath("a", 50, 0.01, 4000)};
  std::vector<PathMetrics> high;
  for (int i = 0; i < 6; ++i) {
    high.push_back(MakePath("p" + std::to_string(i), 50, 0.01, 8000));
  }
  EXPECT_EQ(ChooseQuality(low).resolution, VideoResolution::k1080p);
  EXPECT_EQ(ChooseQuality(high).resolution, VideoResolution::k4k);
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

}  // namespace
}  // namespace multipath
}  // namespace webrtc
