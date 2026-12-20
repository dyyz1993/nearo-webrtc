/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include <cstdint>
#include <cstdio>
#include <string>

#include "modules/multipath/simulated_pipeline.h"

int main() {
  constexpr uint32_t kSeed = 7;
  const webrtc::multipath::PipelineSnapshot snapshot =
      webrtc::multipath::RunSimulatedPipeline(kSeed);
  const std::string json = webrtc::multipath::PipelineSnapshotJson(snapshot);
  std::fputs(json.c_str(), stdout);
  return snapshot.selection.selected.size() ==
                 webrtc::multipath::kSelectedPathCount
             ? 0
             : 1;
}
