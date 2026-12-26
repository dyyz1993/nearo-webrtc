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
#include <string_view>

#include "modules/multipath/testing/multipath_e2e_harness.h"
#include "rtc_base/logging.h"

int main(int argc, char* argv[]) {
  // The `--verbose` trace has to be initialized before the first log
  // message of the process: the logging config's debug severity is frozen
  // at the first `LogMessage`, and that is the level the print decision
  // reads. Setting it this early is what makes the EST and GPROBE verdict
  // lines reach stderr; `LogToDebug` alone (set later, in the harness's
  // flag handling) only lifts the build bar and the lines stay filtered.
  // argv itself is an unchecked array; wrap it once in a bounds checked span
  // and hand only that below (-Wunsafe-buffer-usage), the same shape
  // simulated_pipeline_main.cc uses.
  const std::span<char*> args(argv, static_cast<size_t>(argc));
  for (const char* arg : args) {
    if (arg != nullptr && std::string_view(arg) == "--verbose") {
      webrtc::LoggingConfig logging_config;
      logging_config.set_debug_severity(webrtc::LS_VERBOSE);
      webrtc::InitializeLogging(std::move(logging_config));
      break;
    }
  }
  return webrtc::multipath::testing::RunMultipathHarnessMain(
      static_cast<int>(args.size()), args.data());
}
