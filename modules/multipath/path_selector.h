/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_SELECTOR_H_
#define MODULES_MULTIPATH_PATH_SELECTOR_H_

#include <vector>

#include "modules/multipath/path_types.h"

namespace webrtc {
namespace multipath {

// Selects up to `limit` paths. Delay similarity is the first key: the selector
// keeps the tightest RTT window. Packet loss is the second key inside that
// window. Paths outside the 2-10 Mbps simulation band are rejected.
SelectionResult SelectPaths(const std::vector<PathMetrics>& candidates,
                            int limit = kSelectedPathCount);

bool BandwidthInRange(int bandwidth_kbps);

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_SELECTOR_H_
