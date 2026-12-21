/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

// Executable entry point of the packet level multipath end to end harness.
// All flag handling, scenario building and report writing lives in the
// harness itself (modules/multipath/testing/multipath_e2e_harness.cc); this
// file keeps only the main() so the executable target stays a one liner.
//
// Usage examples:
//   multipath_e2e_harness --list
//   multipath_e2e_harness loss20
//   multipath_e2e_harness --codec=VP8 --duration_ms=12000 sweep

#include <span>

#include "modules/multipath/testing/multipath_e2e_harness.h"

int main(int argc, char* argv[]) {
  // argv itself is an unchecked array; wrap it once in a bounds checked span
  // and hand only that below (-Wunsafe-buffer-usage), the same shape
  // simulated_pipeline_main.cc uses.
  const std::span<char*> args(argv, static_cast<size_t>(argc));
  return webrtc::multipath::testing::RunMultipathHarnessMain(
      static_cast<int>(args.size()), args.data());
}
