/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

// Standalone simulated multipath pipeline. Selects the path set, runs the
// connect phase and a media session over the selected paths with the loss,
// resolution, bitrate cap and duration given on the command line, and prints
// the connect-time and throughput measurements.
//
// Everything is deterministic for a given seed, so runs are reproducible and
// comparable. This is a model of the pipeline (see
// modules/multipath/simulated_pipeline.cc), not the real capture/encode/decode
// stack; the packet level end to end harness lives in
// modules/multipath/testing/.
//
// Usage examples:
//   multipath_simulated_pipeline --loss=0.2 --duration-ms=15000
//   multipath_simulated_pipeline --resolution=4k --bitrate-cap-kbps=25000 --json

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>

#include "modules/multipath/simulated_pipeline.h"

namespace {

constexpr int kExitOk = 0;
constexpr int kExitConnectFailed = 1;
constexpr int kExitUsage = 2;

void PrintUsage(std::FILE* out) {
  std::fputs(
      "simulated multipath pipeline\n"
      "\n"
      "Flags (all optional, --flag=value or --flag value):\n"
      "  --loss=<ratio>          Uniform per packet loss on every path.\n"
      "                          Fraction (0.2) or percent (20). Default 0.\n"
      "  --resolution=<mode>     auto | 720p | 1080p | 1440p | 4k. auto follows the\n"
      "                          bandwidth (720p -> 1080p -> 1440p -> 4k); a\n"
      "                          fixed mode\n"
      "                          pins the resolution and only the bitrate\n"
      "                          adapts. Default auto.\n"
      "  --bitrate-cap-kbps=<n>  Ceiling for the encoded media bitrate, on\n"
      "                          top of the policy caps (1080p 8 Mbps, 1440p\n"
      "                          20 Mbps, 4k 40 Mbps). 0 disables. Default 0.\n"
      "  --duration-ms=<n>       Simulated media duration. Default 10000.\n"
      "  --seed=<n>              RNG seed; same seed, same numbers. Default 7.\n"
      "  --fps=<n>               Capture frame rate. Default 30.\n"
      "  --signaling-delay-ms=<n>  Signaling exchange before path probes.\n"
      "                          Default 80.\n"
      "  --json                  Print the full report as JSON instead of the\n"
      "                          summary text.\n"
      "  --help                  This text.\n"
      "\n"
      "Exit code 0 when the first frame was displayed, 1 when connect did\n"
      "not produce a frame, 2 on a bad flag.\n",
      out);
}

// Returns false when the argument is not a recognized loss form.
bool ParseLoss(const std::string& text, double* out) {
  char* end = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  if (end == nullptr || *end != '\0' || text.empty()) {
    return false;
  }
  // Accept percent for convenience: a value above 1 cannot be a fraction.
  *out = value > 1.0 ? value / 100.0 : value;
  return *out >= 0.0 && *out <= 1.0;
}

bool ParseInt64(const std::string& text, int64_t* out) {
  char* end = nullptr;
  const long long value = std::strtoll(text.c_str(), &end, 10);
  if (end == nullptr || *end != '\0' || text.empty()) {
    return false;
  }
  *out = static_cast<int64_t>(value);
  return true;
}

}  // namespace

int main(int argc, char* argv[]) {
  webrtc::multipath::SimulatedPipelineOptions options;
  bool json = false;
  bool resolution_seen = false;
  std::string resolution_text;

  // argv itself is an unchecked array; wrap it once in a bounds checked span
  // and index only that below (-Wunsafe-buffer-usage).
  const std::span<const char* const> args(argv, static_cast<size_t>(argc));

  auto value_of = [&](int* i) -> std::string {
    const std::string arg = args[static_cast<size_t>(*i)];
    const size_t eq = arg.find('=');
    if (eq != std::string::npos) {
      return arg.substr(eq + 1);
    }
    if (*i + 1 < argc) {
      return args[static_cast<size_t>(++(*i))];
    }
    return std::string();
  };
  auto is = [&](int i, const char* name) {
    const std::string arg = args[static_cast<size_t>(i)];
    const size_t eq = arg.find('=');
    return arg == name || (eq != std::string::npos && arg.substr(0, eq) == name);
  };

  for (int i = 1; i < argc; ++i) {
    const std::string value = value_of(&i);
    if (is(i, "--help") || is(i, "-h")) {
      PrintUsage(stdout);
      return kExitOk;
    } else if (is(i, "--loss") || is(i, "--loss-rate")) {
      if (!ParseLoss(value, &options.loss_ratio)) {
        std::fprintf(stderr, "bad --loss value '%s'\n", value.c_str());
        return kExitUsage;
      }
    } else if (is(i, "--resolution")) {
      resolution_text = value;
      resolution_seen = true;
    } else if (is(i, "--bitrate-cap-kbps") || is(i, "--bitrate_cap_kbps")) {
      int64_t cap = 0;
      if (!ParseInt64(value, &cap) || cap < 0 || cap > 1000000) {
        std::fprintf(stderr, "bad --bitrate-cap-kbps value '%s'\n",
                     value.c_str());
        return kExitUsage;
      }
      options.bitrate_cap_kbps = static_cast<int>(cap);
    } else if (is(i, "--duration-ms")) {
      if (!ParseInt64(value, &options.duration_ms) || options.duration_ms < 0) {
        std::fprintf(stderr, "bad --duration-ms value '%s'\n", value.c_str());
        return kExitUsage;
      }
    } else if (is(i, "--seed")) {
      int64_t seed = 0;
      if (!ParseInt64(value, &seed) || seed < 0 || seed > 0xffffffffll) {
        std::fprintf(stderr, "bad --seed value '%s'\n", value.c_str());
        return kExitUsage;
      }
      options.seed = static_cast<uint32_t>(seed);
    } else if (is(i, "--fps")) {
      int64_t fps = 0;
      if (!ParseInt64(value, &fps) || fps < 1 || fps > 120) {
        std::fprintf(stderr, "bad --fps value '%s'\n", value.c_str());
        return kExitUsage;
      }
      options.fps = static_cast<int>(fps);
    } else if (is(i, "--signaling-delay-ms")) {
      if (!ParseInt64(value, &options.signaling_delay_ms) ||
          options.signaling_delay_ms < 0) {
        std::fprintf(stderr, "bad --signaling-delay-ms value '%s'\n",
                     value.c_str());
        return kExitUsage;
      }
    } else if (is(i, "--json")) {
      json = true;
    } else {
      std::fprintf(stderr, "unknown flag '%s'\n\n", args[static_cast<size_t>(i)]);
      PrintUsage(stderr);
      return kExitUsage;
    }
  }

  if (resolution_seen) {
    if (resolution_text == "auto") {
      options.fixed_resolution = std::nullopt;
    } else {
      std::optional<webrtc::multipath::VideoResolution> parsed =
          webrtc::multipath::ParseResolution(resolution_text);
      if (!parsed) {
        std::fprintf(stderr,
                     "bad --resolution value '%s' (auto, 720p, 1080p, 1440p, "
                     "4k)\n",
                     resolution_text.c_str());
        return kExitUsage;
      }
      options.fixed_resolution = parsed;
    }
  }

  const webrtc::multipath::SimulatedPipelineResult result =
      webrtc::multipath::RunSimulatedPipelineSession(options);

  const std::string text =
      json
          ? webrtc::multipath::SimulatedPipelineResultJson(result)
          : webrtc::multipath::PipelineResultSummaryText(result);
  std::fputs(text.c_str(), stdout);

  return result.connect.first_frame_display_ms >= 0 ? kExitOk
                                                    : kExitConnectFailed;
}
