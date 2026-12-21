/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_SELECTOR_H_
#define MODULES_MULTIPATH_PATH_SELECTOR_H_

#include <optional>
#include <string>
#include <vector>

#include "modules/multipath/path_types.h"

namespace webrtc {
namespace multipath {

struct SelectionOptions {
  int limit = kSelectedPathCount;
  // "Direct path first": when this path is eligible, the chosen set has to
  // contain it. The remaining slots still go to the tightest RTT window.
  std::optional<std::string> preferred_id;
  // Paths that are active right now. A window that keeps them is chosen over
  // a marginally tighter one, so measurement noise does not make the active
  // set flap.
  std::vector<std::string> current_ids;
  int rtt_stickiness_ms = 5;
};

// Selects up to `options.limit` paths. Delay similarity is the first key: the
// selector keeps the tightest RTT window, because packets of one frame then
// arrive close together and reassembly adds little wait. Packet loss is the
// second key inside that window. Paths outside the 2-10 Mbps band are
// rejected.
SelectionResult SelectPaths(const std::vector<PathMetrics>& candidates,
                            const SelectionOptions& options = {});

// Same with default options and the given limit.
SelectionResult SelectPaths(const std::vector<PathMetrics>& candidates,
                            int limit);

bool BandwidthInRange(int bandwidth_kbps);

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_SELECTOR_H_
