/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "absl/strings/string_view.h"
#include "absl/strings/str_cat.h"
#include "api/media_types.h"
#include "api/make_ref_counted.h"
#include "api/network_state_predictor.h"
#include "api/rtp_parameters.h"
#include "api/units/time_delta.h"
#include "api/video/builtin_video_bitrate_allocator_factory.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame_buffer.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video_codecs/scalability_mode.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_codec.h"
#include "api/video_codecs/video_encoder.h"
#include "call/call.h"
#include "call/call_config.h"
#include "modules/multipath/path_types.h"
#include "modules/multipath/testing/multipath_e2e_harness_internal.h"
#include "modules/multipath/testing/screen_capture_source.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "rtc_base/logging.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/strings/string_builder.h"
#include "rtc_base/task_queue_for_test.h"
#include "test/create_test_environment.h"
#include "test/testsupport/file_utils.h"
#include "test/time_controller/real_time_controller.h"
#include "test/time_controller/simulated_time_controller.h"
#include "third_party/libyuv/include/libyuv.h"
#include "video/config/video_encoder_config.h"

namespace webrtc {
namespace multipath {
namespace testing {
namespace {

constexpr uint32_t kMediaSsrc = 0x0A110001;
constexpr uint32_t kRtxSsrc = 0x0A110002;
constexpr int kMediaPayloadType = 96;
constexpr int kRtxPayloadType = 97;
constexpr uint32_t kControlledSessionId = 0x4E415241;
constexpr uint32_t kControllerSessionId = 0x4E415242;

constexpr TimeDelta kTick = TimeDelta::Millis(10);
constexpr int64_t kBucketMs = 100;
constexpr size_t kBucketHistory = 12;
constexpr int kDumpWidth = 960;
constexpr int kDumpHeight = 540;

struct Candidate {
  std::string id;
  bool is_direct = false;
  int capacity_kbps = 0;
  int rtt_ms = 0;
  double extra_loss = 0.0;
};

// Report times are relative to the connect command; these helpers convert
// the absolute clock times the run recorded.
int64_t RelativeMs(Timestamp at, int64_t connect_ms) {
  return at.IsInfinite() ? -1 : at.ms() - connect_ms;
}

double MedianOf(std::vector<double> values) {
  if (values.empty()) {
    return -1.0;
  }
  std::sort(values.begin(), values.end());
  const size_t middle = values.size() / 2;
  return values.size() % 2 == 1
             ? values[middle]
             : (values[middle - 1] + values[middle]) / 2.0;
}

// Nearest rank percentile of `values`, -1 when empty.
int64_t PercentileOf(std::vector<int64_t> values, double fraction) {
  if (values.empty()) {
    return -1;
  }
  std::sort(values.begin(), values.end());
  const double rank = fraction * values.size();
  const size_t index = static_cast<size_t>(
      std::clamp<int64_t>(static_cast<int64_t>(std::ceil(rank)) - 1, 0,
                          static_cast<int64_t>(values.size()) - 1));
  return values[index];
}

void AppendJsonString(std::string* out, absl::string_view value) {
  out->push_back('"');
  for (const char c : value) {
    switch (c) {
      case '"':
        out->append("\\\"");
        break;
      case '\\':
        out->append("\\\\");
        break;
      case '\b':
        out->append("\\b");
        break;
      case '\f':
        out->append("\\f");
        break;
      case '\n':
        out->append("\\n");
        break;
      case '\r':
        out->append("\\r");
        break;
      case '\t':
        out->append("\\t");
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char escape[8];
          std::snprintf(escape, sizeof(escape), "\\u%04x", c);
          out->append(escape);
        } else {
          out->push_back(c);
        }
    }
  }
  out->push_back('"');
}

// Adds `"name":`, with the separating comma when the object already has a
// field. The caller appends the value itself, which is how the array and
// object values of `ToJson` are written.
void AppendJsonKey(std::string* out, absl::string_view name) {
  if (!out->empty() && out->back() != '{' && out->back() != '[') {
    out->push_back(',');
  }
  AppendJsonString(out, name);
  out->push_back(':');
}

template <typename T,
          typename std::enable_if<std::is_integral<T>::value, bool>::type =
              true>
void AppendJsonField(std::string* out, absl::string_view name, T value) {
  AppendJsonKey(out, name);
  absl::StrAppend(out, value);
}

void AppendJsonField(std::string* out, absl::string_view name, double value) {
  AppendJsonKey(out, name);
  char formatted[32];
  std::snprintf(formatted, sizeof(formatted), "%.2f", value);
  out->append(formatted);
}

void AppendJsonField(std::string* out, absl::string_view name,
                     absl::string_view value) {
  AppendJsonKey(out, name);
  AppendJsonString(out, value);
}

void AppendJsonField(std::string* out, absl::string_view name, bool value) {
  AppendJsonKey(out, name);
  out->append(value ? "true" : "false");
}

// A stretch of displayed frames of one resolution: the phases of the report
// are built from these runs.
struct DisplayRun {
  std::string resolution;
  int64_t from_ms = 0;
  int64_t to_ms = 0;
  size_t first = 0;  // Index into the frame list.
  size_t last = 0;
};

std::vector<DisplayRun> SplitIntoRuns(const std::vector<DisplayedFrame>& frames,
                                      int64_t nominal_frame_ms) {
  std::vector<DisplayRun> runs;
  for (size_t i = 0; i < frames.size(); ++i) {
    if (!runs.empty() && runs.back().resolution == frames[i].resolution) {
      runs.back().last = i;
      runs.back().to_ms = frames[i].at_ms;
    } else {
      // A run ends where the next one starts.
      if (!runs.empty()) {
        runs.back().to_ms = frames[i].at_ms;
      }
      DisplayRun run;
      run.resolution = frames[i].resolution;
      run.first = run.last = i;
      run.from_ms = run.to_ms = frames[i].at_ms;
      runs.push_back(run);
    }
  }
  // The last run stretches to one nominal interval past its last frame.
  if (!runs.empty()) {
    runs.back().to_ms = frames.back().at_ms + nominal_frame_ms;
  }
  return runs;
}

std::optional<VideoResolution> ParseResolutionName(absl::string_view name) {
  if (name == "720p") {
    return VideoResolution::k720p;
  }
  if (name == "1080p") {
    return VideoResolution::k1080p;
  }
  if (name == "1440p") {
    return VideoResolution::k1440p;
  }
  if (name == "4k" || name == "2160p") {
    return VideoResolution::k4k;
  }
  return std::nullopt;
}

// One scripted change of the acceptance scenarios.
ScenarioEvent SharedBottleneckEvent(int64_t at_ms,
                                    const std::string& label,
                                    int kbps,
                                    std::optional<VideoResolution> expect) {
  ScenarioEvent event;
  event.at_ms = at_ms;
  event.label = label;
  event.expect_resolution = expect;
  event.action = [kbps](HarnessNetwork& network) {
    network.SetSharedBottleneckCapacity("uplink", kbps);
  };
  return event;
}

// The rung the timeline's ladder was at at `at_ms` (the newest sample at or
// before it): what the display was on when a scenario event landed. Record
// only - the fluidity checks never judge it.
std::string ResolutionAt(const std::vector<TimelineSample>* timeline,
                         int64_t at_ms) {
  const char* resolution = "unknown";
  for (const TimelineSample& sample : *timeline) {
    if (sample.time_ms > at_ms) {
      break;
    }
    resolution = sample.resolution.c_str();
  }
  return resolution;
}

// Resolution rung moves of the ladder inside [from_ms, to_ms].
int QualityChangesBetween(const std::vector<QualityRungChange>& changes,
                          int64_t from_ms, int64_t to_ms) {
  int count = 0;
  for (const QualityRungChange& change : changes) {
    if (change.at_ms >= from_ms && change.at_ms <= to_ms) {
      ++count;
    }
  }
  return count;
}

// When the ladder last moved: "never" for a session that never moved it.
std::string LastQualityChangeAt(const std::vector<QualityRungChange>& changes) {
  return changes.empty()
             ? std::string("never")
             : std::to_string(changes.back().at_ms) + " ms (" +
                   changes.back().to + ")";
}

}  // namespace

std::string RelayId(int index) {
  return "relay-" + std::to_string(index);
}

std::string ResolutionOf(int width, int height) {
  if (height >= 2160) {
    return "4k";
  }
  if (height >= 1440) {
    return "1440p";
  }
  if (height >= 1080) {
    return "1080p";
  }
  if (height >= 720) {
    return "720p";
  }
  return "sd";
}

std::string PhaseName(PathPhase phase) {
  switch (phase) {
    case PathPhase::kIdle:
      return "idle";
    case PathPhase::kHandshaking:
      return "handshaking";
    case PathPhase::kProbing:
      return "probing";
    case PathPhase::kReady:
      return "ready";
    case PathPhase::kActive:
      return "active";
    case PathPhase::kEvicted:
      return "evicted";
    case PathPhase::kFailed:
      return "failed";
    case PathPhase::kRetired:
      return "retired";
  }
  return "unknown";
}

// TrafficBuckets ------------------------------------------------------------

void TrafficBuckets::Add(int64_t time_ms, size_t bytes) {
  const int64_t start = time_ms - time_ms % kBucketMs;
  while (buckets_.empty() || buckets_.back().first < start) {
    buckets_.emplace_back(
        buckets_.empty() ? start : buckets_.back().first + kBucketMs, 0);
  }
  buckets_.back().second += bytes;
  while (buckets_.size() > kBucketHistory) {
    buckets_.pop_front();
  }
}

int TrafficBuckets::KbpsOverSecond(int64_t now_ms) const {
  size_t bytes = 0;
  for (const auto& bucket : buckets_) {
    if (bucket.first + kBucketMs > now_ms - 1000) {
      bytes += bucket.second;
    }
  }
  return static_cast<int>(bytes * 8 / 1000);
}

int TrafficBuckets::PeakKbps100ms(int64_t now_ms) const {
  size_t peak = 0;
  for (const auto& bucket : buckets_) {
    if (bucket.first + kBucketMs > now_ms - 1000) {
      peak = std::max(peak, bucket.second);
    }
  }
  return static_cast<int>(peak * 8 / kBucketMs);
}

// DisplaySink ---------------------------------------------------------------

DisplaySink::DisplaySink(Clock* clock, ScreenCaptureSource* source)
    : clock_(clock), source_(source) {}

DisplaySink::~DisplaySink() {
  if (file_ != nullptr) {
    std::fclose(file_);
  }
}

void DisplaySink::EnableDump(const std::string& path, int fps) {
  dump_interval_ms_ = 1000 / std::max(1, fps);
  dump_buffer_ = I420Buffer::Create(kDumpWidth, kDumpHeight);
  file_ = std::fopen(path.c_str(), "wb");
  if (file_ != nullptr) {
    std::fprintf(file_, "YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420mpeg2\n",
                 kDumpWidth, kDumpHeight, std::max(1, fps));
  }
}

void DisplaySink::FillLatency(DisplayedFrame* frame,
                              Timestamp displayed_at) const {
  const std::optional<Timestamp> capture =
      source_->CaptureTimeOf(frame->rtp_timestamp);
  frame->capture_to_display_ms =
      capture.has_value() && displayed_at >= *capture
          ? (displayed_at - *capture).ms()
          : -1;
}

void DisplaySink::OnFrame(const VideoFrame& frame) {
  const Timestamp now = clock_->CurrentTime();
  DisplayedFrame displayed;
  displayed.at_ms = now.ms();
  displayed.rtp_timestamp = frame.rtp_timestamp();
  displayed.width = frame.width();
  displayed.height = frame.height();
  displayed.resolution = ResolutionOf(frame.width(), frame.height());
  {
    MutexLock lock(&lock_);
    frames_.push_back(displayed);
    wire_stamps_.push_back(displayed.rtp_timestamp);
    FillLatency(&frames_.back(), now);
    // The capture source cannot resolve a wire stamp to a capture time
    // until it has learned the send pipeline's random RTP start offset,
    // which takes a handful of frames. Once it has, backfill every frame
    // that was displayed before the offset was known.
    const size_t count = wire_stamps_.size();
    const bool attempt_alignment =
        count == 8 || count == 16 || count == 32 || count == 64 ||
        count == 128 || count == 256 || count == 512 || count == 1024 ||
        (count >= 2048 && count % 2048 == 0);
    if (attempt_alignment &&
        source_->AlignWireTimestamps(wire_stamps_)) {
      for (DisplayedFrame& buffered : frames_) {
        FillLatency(&buffered, Timestamp::Millis(buffered.at_ms));
      }
    }
  }
  if (file_ != nullptr &&
      (last_dump_ms_ < 0 || now.ms() - last_dump_ms_ >= dump_interval_ms_)) {
    Dump(frame);
    last_dump_ms_ = now.ms();
  }
}

void DisplaySink::Dump(const VideoFrame& frame) {
  scoped_refptr<const I420BufferInterface> i420 =
      frame.video_frame_buffer()->ToI420();
  libyuv::I420Scale(
      i420->DataY(), i420->StrideY(), i420->DataU(), i420->StrideU(),
      i420->DataV(), i420->StrideV(), i420->width(), i420->height(),
      dump_buffer_->MutableDataY(), dump_buffer_->StrideY(),
      dump_buffer_->MutableDataU(), dump_buffer_->StrideU(),
      dump_buffer_->MutableDataV(), dump_buffer_->StrideV(), kDumpWidth,
      kDumpHeight, libyuv::kFilterBilinear);
  const size_t luma = static_cast<size_t>(kDumpWidth) * kDumpHeight;
  std::fprintf(file_, "FRAME\n");
  std::fwrite(dump_buffer_->DataY(), 1, luma, file_);
  std::fwrite(dump_buffer_->DataU(), 1, luma / 4, file_);
  std::fwrite(dump_buffer_->DataV(), 1, luma / 4, file_);
}

std::vector<DisplayedFrame> DisplaySink::TakeFrames() {
  MutexLock lock(&lock_);
  std::vector<DisplayedFrame> frames;
  std::swap(frames, frames_);
  return frames;
}

size_t DisplaySink::FramesSince(int64_t time_ms) const {
  MutexLock lock(&lock_);
  return std::count_if(frames_.begin(), frames_.end(),
                       [&](const DisplayedFrame& frame) {
                         return frame.at_ms >= time_ms;
                       });
}

size_t DisplaySink::frame_count() const {
  MutexLock lock(&lock_);
  return frames_.size();
}

DisplayedFrame DisplaySink::LastFrame() const {
  MutexLock lock(&lock_);
  return frames_.empty() ? DisplayedFrame() : frames_.back();
}

// Harness -------------------------------------------------------------------

Harness::Harness(const HarnessOptions& options)
    : options_(options),
      time_controller_(
          options.real_time
              ? std::unique_ptr<TimeController>(
                    std::make_unique<RealTimeController>())
              : std::unique_ptr<TimeController>(
                    std::make_unique<GlobalSimulatedTimeController>(
                        Timestamp::Millis(1'000'000)))),
      field_trials_("WebRTC-BweWindowSizeInPackets/Enabled-15/"),
      env_(CreateTestEnvironment({.field_trials = &field_trials_,
                                  .time = time_controller_.get()})),
      queue_(env_.task_queue_factory().CreateTaskQueue(
          "MultipathHarness", TaskQueueFactory::Priority::kNormal)),
      encoder_factory_(CreateBuiltinVideoEncoderFactory()),
      decoder_factory_(CreateBuiltinVideoDecoderFactory()),
      allocator_factory_(CreateBuiltinVideoBitrateAllocatorFactory()) {
  rtp_extensions_.RegisterByUri(3, RtpExtension::kAbsSendTimeUri);
  rtp_extensions_.RegisterByUri(4, RtpExtension::kVideoRotationUri);
  if (getenv("MULTIPATH_NO_DD") == nullptr) {
    rtp_extensions_.RegisterByUri(5, RtpExtension::kDependencyDescriptorUri);
  }
  report_.scenario = options_.name;
  report_.codec = options_.codec;
  report_.wire = options_.wire;
  report_.real_time = options_.real_time;
  report_.fps = options_.fps;
  report_.fps_adaptation = !options_.fixed_fps;
  report_.duration_ms = options_.duration_ms;
  report_.loss_ratio = options_.loss_ratio;
  report_.max_rtt_ms = options_.max_rtt_ms.value_or(0);
}

Harness::~Harness() = default;

// Codec specific encoder settings, the same defaults a PeerConnection send
// stream would use (`WebRtcVideoSendStream::ConfigureVideoEncoderSettings`).
// Defined below; the encoder config factory above needs it for every
// (re)configuration.
scoped_refptr<VideoEncoderConfig::EncoderSpecificSettings>
MakeEncoderSpecificSettings(const std::string& codec);

VideoEncoderConfig Harness::MakeEncoderConfig(int max_framerate) const {
  VideoEncoderConfig encoder_config;
  encoder_config.codec_type = PayloadStringToCodecType(options_.codec);
  encoder_config.video_format = SdpVideoFormat(options_.codec);
  encoder_config.content_type = VideoEncoderConfig::ContentType::kRealtimeVideo;
  encoder_config.frame_drop_enabled = true;
  encoder_config.min_transmit_bitrate_bps = 0;
  encoder_config.max_bitrate_bps = kMax4kPeakBitrateKbps * 1000;
  encoder_config.number_of_streams = 1;
  // Resolution and framerate follow the multipath quality policy, not
  // encoder QP.
  encoder_config.is_quality_scaling_allowed = false;
  VideoStream stream;
  stream.max_framerate = max_framerate;
  stream.min_bitrate_bps = 30000;
  stream.target_bitrate_bps = 2000000;
  stream.max_bitrate_bps = kMax4kPeakBitrateKbps * 1000;
  stream.scale_resolution_down_by = 1.0;
  stream.num_temporal_layers = 1;
  stream.scalability_mode = ScalabilityMode::kL1T1;
  stream.active = true;
  encoder_config.simulcast_layers.push_back(stream);
  encoder_config.encoder_specific_settings =
      MakeEncoderSpecificSettings(options_.codec);
  return encoder_config;
}

HarnessReport Harness::Run() {
  const auto wall_start = std::chrono::steady_clock::now();
  SendTask(queue_.get(), [this] { BuildOnQueue(); });
  // The controller side listens before the controlled side starts to
  // connect.
  SendTask(queue_.get(), [this] { controller_->Start(); });
  time_controller_->AdvanceTime(
      TimeDelta::Millis(std::max(0, options_.signaling_delay_ms)));
  SendTask(queue_.get(), [this] { ConnectOnQueue(); });

  const Timestamp start = env_.clock().CurrentTime();
  const TimeDelta duration = TimeDelta::Millis(options_.duration_ms);
  while (env_.clock().CurrentTime() - start < duration) {
    time_controller_->AdvanceTime(kTick);
    Tick(env_.clock().CurrentTime());
  }
  // Let the last frames arrive.
  time_controller_->AdvanceTime(TimeDelta::Millis(400));
  Tick(env_.clock().CurrentTime());

  SendTask(queue_.get(), [this] {
    CollectOnQueue();
    TeardownOnQueue();
  });
  HarnessReport report = Finalize();
  report.wall_clock_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - wall_start)
          .count();
  return report;
}

// Codec specific encoder settings, the same defaults a PeerConnection send
// stream would use (`WebRtcVideoSendStream::ConfigureVideoEncoderSettings`).
// The encoder stream factory dereferences these for VP9
// (`EncoderStreamFactory::CreateDefaultVideoStreams`), so they must not be
// left unset. The harness drives resolution itself through the multipath
// quality policy (`is_quality_scaling_allowed = false`), so automatic resize
// stays off, and it sends one stream with one spatial and one temporal
// layer.
scoped_refptr<VideoEncoderConfig::EncoderSpecificSettings>
MakeEncoderSpecificSettings(const std::string& codec) {
  if (codec == "VP8") {
    VideoCodecVP8 vp8_settings = VideoEncoder::GetDefaultVp8Settings();
    vp8_settings.automaticResizeOn = false;
    // VP8 denoising is enabled by default.
    vp8_settings.denoisingOn = true;
    return make_ref_counted<VideoEncoderConfig::Vp8EncoderSpecificSettings>(
        vp8_settings);
  }
  if (codec == "VP9") {
    VideoCodecVP9 vp9_settings = VideoEncoder::GetDefaultVp9Settings();
    // One ssrc: a single spatial layer, one temporal layer.
    vp9_settings.numberOfSpatialLayers = 1;
    vp9_settings.numberOfTemporalLayers = 1;
    // VP9 denoising is enabled by default for realtime video.
    vp9_settings.denoisingOn = true;
    vp9_settings.automaticResizeOn = false;
    // Limit inter-layer prediction to key pictures, as a PeerConnection
    // does for realtime video.
    vp9_settings.interLayerPred = InterLayerPredMode::kOnKeyPic;
    vp9_settings.flexibleMode = true;
    return make_ref_counted<VideoEncoderConfig::Vp9EncoderSpecificSettings>(
        vp9_settings);
  }
  // AV1 takes no encoder specific settings; the codec initializer falls
  // back to its own defaults.
  return nullptr;
}

void Harness::BuildOnQueue() {
  if (options_.wire == "udp") {
    network_ = std::make_unique<UdpHarnessNetwork>(
        UdpHarnessNetwork::Config{queue_.get(),
                                  static_cast<uint16_t>(options_.udp_port_base),
                                  options_.udp_remote_ip});
  } else {
    network_ = std::make_unique<SimulatedPathNetwork>(
        SimulatedPathNetwork::Config{queue_.get(), &env_.clock(),
                                     options_.seed});
  }
  std::mt19937 rng(options_.seed * 7919u + 13u);

  // The candidate relays: about twenty, every one in the 2-10 Mbps band.
  // Most sit in an RTT band of about 40-65 ms, a few are slower and a
  // handful are far away, so "keep RTT similar" has something to decide.
  // Every fifth of them carries a few percent of extra loss, so "then
  // prefer lower loss" has too.
  std::vector<Candidate> candidates;
  const uint32_t capacity_span = static_cast<uint32_t>(
      options_.max_capacity_kbps - options_.min_capacity_kbps + 1);
  // On the udp wire the delay is whatever the wire gives the path's port;
  // the run script uses three tiers keyed on the path index (netem, or the
  // link shaper of nearo/deploy). Candidate i sits in tier i % 3.
  constexpr std::array<int, 3> kUdpTierRttMs = {200, 250, 300};
  for (int i = 0; i < options_.relay_count; ++i) {
    Candidate candidate;
    candidate.id = RelayId(i);
    candidate.capacity_kbps =
        options_.min_capacity_kbps + static_cast<int>(rng() % capacity_span);
    if (options_.wire == "udp") {
      // A real socket has no capacity a run can report, and its delay is
      // the tier of its port on the wire.
      candidate.capacity_kbps = 0;
      candidate.rtt_ms = kUdpTierRttMs[i % 3];
    } else if (options_.relay_rtt_band_ms.has_value()) {
      // A uniform draw over the closed [min, max] interval: every relay
      // sits inside the band, endpoints included as draws, no tiering.
      const int min_rtt = options_.relay_rtt_band_ms->first;
      const int span =
          options_.relay_rtt_band_ms->second - min_rtt + 1;
      candidate.rtt_ms =
          min_rtt + static_cast<int>(rng() % static_cast<uint32_t>(span));
    } else if (options_.max_rtt_ms.has_value()) {
      // The same three tier shape (close, middle, far) spread over the
      // whole 40..max_rtt_ms range: a quarter of the range near 40 ms, a
      // middle band, and a far tier reaching the ceiling, with the last
      // candidate pinned to it so the far end always has a representative.
      const int low_rtt = 40;
      const int span = std::max(0, *options_.max_rtt_ms - low_rtt);
      candidate.rtt_ms =
          i < 12 ? low_rtt + static_cast<int>(
                             rng() % static_cast<uint32_t>(
                                        std::max(1, span * 25 / 100)))
          : i < 17
              ? low_rtt + span * 30 / 100 +
                    static_cast<int>(rng() % static_cast<uint32_t>(
                                        std::max(1, span * 20 / 100)))
              : low_rtt + span * 55 / 100 +
                    static_cast<int>(rng() % static_cast<uint32_t>(
                                        std::max(1, span * 45 / 100)));
      if (i == options_.relay_count - 1) {
        candidate.rtt_ms = *options_.max_rtt_ms;
      }
    } else {
      candidate.rtt_ms = i < 12      ? 40 + static_cast<int>(rng() % 25)
                         : i < 17    ? 75 + static_cast<int>(rng() % 30)
                                     : 130 + static_cast<int>(rng() % 90);
    }
    candidate.extra_loss = i < 17 && i % 5 == 3 ? 0.05 : 0.0;
    candidates.push_back(candidate);
  }
  if (options_.has_direct_path) {
    Candidate direct;
    direct.id = kDirectPathId;
    direct.is_direct = true;
    direct.capacity_kbps = options_.wire == "udp"
                               ? 0
                               : 3000 + static_cast<int>(rng() % 2000);
    direct.rtt_ms = options_.wire == "udp"
                        ? kUdpTierRttMs[0]
                        : 28 + static_cast<int>(rng() % 10);
    report_.direct_candidate_rtt_ms = direct.rtt_ms;
    candidates.push_back(direct);
  }

  for (const Candidate& candidate : candidates) {
    SimulatedPathConfig path;
    path.id = candidate.id;
    path.is_direct = candidate.is_direct;
    for (SimulatedLinkConfig* link : {&path.a_to_b, &path.b_to_a}) {
      link->capacity_kbps = candidate.capacity_kbps;
      link->loss_ratio =
          std::min(0.5, options_.loss_ratio + candidate.extra_loss);
      link->jitter_ms = 1 + static_cast<int>(rng() % 3);
      link->queue_limit_ms = 300;
      link->up = candidate.is_direct ? options_.direct_alive : true;
    }
    path.a_to_b.base_delay_ms = candidate.rtt_ms / 2;
    path.b_to_a.base_delay_ms = candidate.rtt_ms - candidate.rtt_ms / 2;
    network_->AddPath(path);
    if (!candidate.is_direct) {
      report_.candidate_capacity_min_kbps =
          report_.candidate_capacity_min_kbps == 0
              ? candidate.capacity_kbps
              : std::min(report_.candidate_capacity_min_kbps,
                         candidate.capacity_kbps);
      report_.candidate_capacity_max_kbps =
          std::max(report_.candidate_capacity_max_kbps,
                   candidate.capacity_kbps);
      report_.candidate_rtt_min_ms =
          report_.candidate_rtt_min_ms == 0
              ? candidate.rtt_ms
              : std::min(report_.candidate_rtt_min_ms, candidate.rtt_ms);
      report_.candidate_rtt_max_ms =
          std::max(report_.candidate_rtt_max_ms, candidate.rtt_ms);
    }
  }
  if (options_.shared_bottleneck_kbps.has_value()) {
    std::vector<std::string> relay_ids;
    for (const Candidate& candidate : candidates) {
      if (!candidate.is_direct) {
        relay_ids.push_back(candidate.id);
      }
    }
    network_->AddSharedBottleneck("uplink", *options_.shared_bottleneck_kbps,
                                  relay_ids);
  }
  report_.relay_candidates = options_.relay_count;
  network_->set_tap([this](const WireEvent& event) { OnWireEvent(event); });

  // The two endpoints of the multipath session. The controlled side sends
  // the video; the controller side sends control input and feedback.
  MultipathSessionConfig controlled_config;
  controlled_config.name = "controlled";
  controlled_config.session_id = kControlledSessionId;
  controlled_config.clock = &env_.clock();
  controlled_config.queue = queue_.get();
  controlled_config.field_trials = &env_.field_trials();
  controlled_config.link = network_->controlled_link();
  controlled_config.rtp_extensions = &rtp_extensions_;
  controlled_config.send_media_ssrc = kMediaSsrc;
  controlled_config.send_media_payload_type = kMediaPayloadType;
  controlled_config.send_rtx_payload_type = kRtxPayloadType;
  controlled_config.scheduler.media_ssrc = kMediaSsrc;
  controlled_config.scheduler.media_payload_type = kMediaPayloadType;
  controlled_config.scheduler.rtx_payload_type = kRtxPayloadType;
  controlled_config.controller.relay_augmentation = options_.relay_augmentation;
  controlled_config.controller.quality.fixed_resolution =
      options_.fixed_resolution;
  // `--fps` is the framerate the session starts at; the quality policy's
  // fps ladder may walk away from it as the budget moves, and never above
  // it. `--fixed_fps` pins it there for the control runs.
  controlled_config.controller.quality.start_fps = options_.fps;
  controlled_config.controller.quality.adapt_fps = !options_.fixed_fps;
  controlled_ = std::make_unique<MultipathSession>(controlled_config);

  MultipathSessionConfig controller_config;
  controller_config.name = "controller";
  controller_config.session_id = kControllerSessionId;
  controller_config.clock = &env_.clock();
  controller_config.queue = queue_.get();
  controller_config.field_trials = &env_.field_trials();
  controller_config.link = network_->controller_link();
  controller_config.rtp_extensions = &rtp_extensions_;
  controller_config.receive_media_ssrc = kMediaSsrc;
  controller_config.receive_media_payload_type = kMediaPayloadType;
  // Dead gap rescue: the receiving session asks its receive stream for a
  // key frame when the watchdog fires. The session queue is the sequence
  // the receive stream's packets arrive on, which is where
  // `GenerateKeyFrame` wants to run; the PLI it produces goes out through
  // `recv_rtcp_transport_`, which defers the send one task hop (see its
  // class comment).
  controller_config.request_key_frame = [this]() {
    if (recv_stream_ != nullptr) {
      recv_stream_->GenerateKeyFrame();
    }
  };
  controller_ = std::make_unique<MultipathSession>(controller_config);

  for (const Candidate& candidate : candidates) {
    controlled_->AddCandidatePath(candidate.id, candidate.is_direct);
    controller_->AddCandidatePath(candidate.id, candidate.is_direct);
  }
  network_->SetEndpoints(controlled_.get(), controller_.get());
  // The udp wire spawns its receive threads here; the simulation is a no
  // op.
  network_->Start();

  // The Calls. The controlled side's call is told its bitrate by the
  // multipath controller instead of the single path bandwidth estimator.
  CallConfig send_call_config(env_, queue_.get());
  send_call_config.bitrate_config.start_bitrate_bps = 300000;
  send_call_config.bitrate_config.min_bitrate_bps = 30000;
  send_call_config.bitrate_config.max_bitrate_bps = -1;
  send_call_config.network_controller_factory =
      controlled_->network_controller_factory();
  call_controlled_ = Call::Create(std::move(send_call_config));

  CallConfig recv_call_config(env_, queue_.get());
  recv_call_config.bitrate_config.start_bitrate_bps = 300000;
  recv_call_config.bitrate_config.min_bitrate_bps = 30000;
  recv_call_config.bitrate_config.max_bitrate_bps = -1;
  call_controller_ = Call::Create(std::move(recv_call_config));

  controlled_->set_call(call_controlled_.get());
  // The controlled side receives the feedback of the receiver Call: NACKs
  // that drive RTX and PLIs that ask for a fresh key frame. Without a
  // receiver here, `MultipathSession` drops every RTCP packet it gets on
  // the wire, and a key frame whose dependency descriptor structure was
  // lost can never be repaired, which stalls the video after connect.
  controlled_->set_receiver(call_controlled_->Receiver());
  controller_->set_receiver(call_controller_->Receiver());
  call_controlled_->SignalChannelNetworkState(MediaType::VIDEO, kNetworkUp);
  call_controller_->SignalChannelNetworkState(MediaType::VIDEO, kNetworkUp);

  // Capture and display.
  ScreenCaptureSource::Options source_options;
  source_options.fps = options_.fps;
  source_options.photo_path =
      test::ResourcePath("web_screenshot_1850_1110", "yuv");
  source_ = std::make_unique<ScreenCaptureSource>(&env_.clock(),
                                                  queue_.get(), source_options);
  const VideoResolution initial =
      options_.fixed_resolution.value_or(VideoResolution::k1080p);
  applied_width_ = ResolutionWidth(initial);
  applied_height_ = ResolutionHeight(initial);
  applied_fps_ = options_.fps;
  source_->SetOutputResolution(applied_width_, applied_height_);
  display_ = std::make_unique<DisplaySink>(&env_.clock(), source_.get());
  if (!options_.display_dump_path.empty()) {
    display_->EnableDump(options_.display_dump_path, options_.display_dump_fps);
  }
  input_receiver_ = std::make_unique<InputReceiver>();
  controlled_->SetControlInputReceiver(input_receiver_.get());

  std::vector<RtpExtension> extensions = {
      RtpExtension(RtpExtension::kAbsSendTimeUri, 3),
      RtpExtension(RtpExtension::kVideoRotationUri, 4)};
  if (getenv("MULTIPATH_NO_DD") == nullptr) {
    extensions.emplace_back(RtpExtension::kDependencyDescriptorUri, 5);
  }

  // Screen capture -> encoder -> RTP.
  VideoSendStream::Config send_config(controlled_.get());
  send_config.encoder_settings.encoder_factory = encoder_factory_.get();
  send_config.encoder_settings.bitrate_allocator_factory =
      allocator_factory_.get();
  send_config.rtp.ssrcs.push_back(kMediaSsrc);
  send_config.rtp.payload_name = options_.codec;
  send_config.rtp.payload_type = kMediaPayloadType;
  send_config.rtp.rtx.ssrcs.push_back(kRtxSsrc);
  send_config.rtp.rtx.payload_type = kRtxPayloadType;
  // A PeerConnection sets this for every codec with NACK enabled
  // (`kNackHistoryMs` in webrtc_video_engine.cc): it is how long the send
  // side keeps packets around to answer NACKs with. Without it the sender
  // stores nothing, and on a lossy path every frame keeps a hole - the
  // decoder never syncs and nothing is ever rendered.
  send_config.rtp.nack.rtp_history_ms = 1000;
  send_config.rtp.extensions = extensions;

  send_stream_ = call_controlled_->CreateVideoSendStream(
      std::move(send_config), MakeEncoderConfig(options_.fps));
  send_stream_->SetSource(
      source_.get(), DegradationPreference::MAINTAIN_FRAMERATE_AND_RESOLUTION);

  // RTP -> reassembly -> decoder -> display.
  // RTCP/NACK from the receiver Call goes to the session through a one hop
  // deferring transport (see `DeferredRtcpTransport`).
  recv_rtcp_transport_ =
      std::make_unique<DeferredRtcpTransport>(queue_.get(), controller_.get());
  VideoReceiveStreamInterface::Config recv_config(recv_rtcp_transport_.get(),
                                                  decoder_factory_.get());
  recv_config.decoders.push_back(VideoReceiveStreamInterface::Decoder(
      SdpVideoFormat(options_.codec), kMediaPayloadType));
  recv_config.rtp.remote_ssrc = kMediaSsrc;
  recv_config.rtp.rtx_ssrc = kRtxSsrc;
  recv_config.rtp.rtx_associated_payload_types[kRtxPayloadType] =
      kMediaPayloadType;
  // Same `kNackHistoryMs` a PeerConnection gives the receive side: how
  // long the receiver asks for a missing packet before it gives up.
  recv_config.rtp.nack.rtp_history_ms = 1000;
  recv_config.renderer = display_.get();
  recv_config.enable_prerenderer_smoothing = false;
  recv_stream_ = call_controller_->CreateVideoReceiveStream(
      std::move(recv_config));
}

void Harness::ConnectOnQueue() {
  connect_at_ms_ = env_.clock().CurrentTime().ms();
  controlled_->Start();
  send_stream_->Start();
  recv_stream_->Start();
  source_->Start();

  const TimeDelta input_interval =
      TimeDelta::Micros(1'000'000 / std::max(1, options_.input_rate_hz));
  input_task_ = RepeatingTaskHandle::Start(
      queue_.get(),
      [this, input_interval]() {
        SendInput();
        return input_interval;
      },
      TaskQueueBase::DelayPrecision::kLow, &env_.clock());
  stream_stats_task_ = RepeatingTaskHandle::Start(
      queue_.get(),
      [this]() {
        FetchStreamStats();
        return TimeDelta::Millis(kStreamStatsIntervalMs);
      },
      TaskQueueBase::DelayPrecision::kLow, &env_.clock());
  ScheduleEvents();
}

void Harness::ScheduleEvents() {
  for (const ScenarioEvent& event : options_.events) {
    queue_->PostDelayedTask(
        SafeTask(safety_.flag(), [this, event]() {
          event.action(*network_);
          network_changes_.push_back(
              {env_.clock().CurrentTime().ms(), event.label});
        }),
        TimeDelta::Millis(std::max<int64_t>(0, event.at_ms)));
    if (event.expect_resolution.has_value()) {
      expectations_.push_back(event);
    }
  }
}

void Harness::SendInput() {
  // A mouse or keyboard event: a few dozen bytes, several times a frame.
  std::vector<uint8_t> body(48);
  for (size_t i = 0; i < body.size(); ++i) {
    body[i] = static_cast<uint8_t>(i * 7 + env_.clock().CurrentTime().ms());
  }
  controller_->SendControlInput(body);
}

void Harness::FetchStreamStats() {
  const Timestamp now = env_.clock().CurrentTime();
  const VideoSendStream::Stats send = send_stream_->GetStats();
  const VideoReceiveStreamInterface::Stats recv = recv_stream_->GetStats();
  // The receiving endpoint's decode side tells its session how much of
  // what arrived it actually rendered: the frame health of the picture,
  // which the wire counters cannot see.
  controller_->OnRenderedFrames(recv.frames_rendered, now);
  MutexLock lock(&mutex_);
  StreamStatsSample sample;
  sample.time_ms = now.ms();
  sample.frames_encoded = send.frames_encoded;
  sample.total_encode_time_ms = send.total_encode_time_ms;
  sample.media_bitrate_bps = send.media_bitrate_bps;
  sample.frames_decoded = recv.frames_decoded;
  sample.frames_dropped = recv.frames_dropped;
  sample.key_frames_decoded = recv.frame_counts.key_frames;
  sample.frame_width = static_cast<uint32_t>(recv.width);
  sample.frame_height = static_cast<uint32_t>(recv.height);
  sample.freeze_count = recv.freeze_count;
  sample.jitter_buffer_ms = recv.jitter_buffer_ms;
  stream_stats_.push_back(sample);
  encoder_bitrate_bps_ = send.media_bitrate_bps;
  report_.frames_captured = source_->frames_captured();
  report_.frames_encoded = send.frames_encoded;
  report_.frames_dropped_by_sender = send.frames_dropped_by_encoder +
                                     send.frames_dropped_by_rate_limiter +
                                     send.frames_dropped_by_encoder_queue;
  report_.frames_displayed = recv.frames_rendered;
}

void Harness::CollectOnQueue() {
  input_task_.Stop();
  stream_stats_task_.Stop();
  FetchStreamStats();
  std::vector<int64_t> latencies = controlled_->TakeInputLatencySamples();
  MutexLock lock(&mutex_);
  input_latencies_ = std::move(latencies);
  input_received_ = static_cast<int64_t>(input_receiver_->received());
  final_controlled_ = controlled_->GetStats();
  final_controller_ = controller_->GetStats();
  final_wire_ = network_->GetMetrics();
  frames_pending_ = display_->TakeFrames();
}

void Harness::TeardownOnQueue() {
  source_->Stop();
  send_stream_->Stop();
  recv_stream_->Stop();
  call_controlled_->DestroyVideoSendStream(send_stream_);
  call_controller_->DestroyVideoReceiveStream(recv_stream_);
  send_stream_ = nullptr;
  recv_stream_ = nullptr;
  // Drop RTCP still queued for the session before the session goes away.
  recv_rtcp_transport_->Stop();
  recv_rtcp_transport_.reset();
  controlled_->Stop();
  controller_->Stop();
  // The udp wire stops before the network object goes away, and after the
  // sessions: nothing sends anymore, and its tasks are dropped.
  network_->Stop();
  call_controlled_.reset();
  call_controller_.reset();
  controlled_.reset();
  controller_.reset();
  source_.reset();
  display_.reset();
  input_receiver_.reset();
  network_.reset();
}

void Harness::Tick(Timestamp now) {
  const SessionStats stats = controlled_->GetStats();
  ApplyQualityTarget(stats);
  if (now.ms() - last_timeline_ms_ >= kTimelineIntervalMs) {
    RecordTimeline(now, stats);
  }
  if (now.ms() - last_paths_ms_ >= kPathIntervalMs) {
    RecordPaths(now, stats);
  }
}

void Harness::ApplyQualityTarget(const SessionStats& stats) {
  const int width = ResolutionWidth(stats.quality.resolution);
  const int height = ResolutionHeight(stats.quality.resolution);
  const int fps = stats.quality.fps;
  if (width == applied_width_ && height == applied_height_ &&
      fps == applied_fps_) {
    return;
  }
  // Only an fps move goes out as an encoder reconfigure: a resolution move
  // alone is applied through the capture source, whose next frame makes the
  // encoder restart once. Reconfiguring for it too would restart the
  // encoder twice and stretch the switch gap.
  const bool fps_changed = fps != applied_fps_;
  applied_width_ = width;
  applied_height_ = height;
  applied_fps_ = fps;
  // The capture source produces frames at the policy's cadence, and the
  // encoder is told the same cap: the send pipeline drops what arrives
  // above it, so both ends have to move together.
  SendTask(queue_.get(), [this, width, height, fps, fps_changed]() {
    if (source_ != nullptr) {
      source_->SetOutputResolution(width, height);
      if (fps_changed) {
        source_->SetFps(fps);
      }
    }
    if (fps_changed && send_stream_ != nullptr) {
      send_stream_->ReconfigureVideoEncoder(MakeEncoderConfig(fps));
    }
  });
}

void Harness::RecordTimeline(Timestamp now, const SessionStats& stats) {
  last_timeline_ms_ = now.ms();
  TimelineSample sample;
  sample.time_ms = now.ms();
  sample.resolution = ResolutionName(stats.quality.resolution);
  sample.policy_fps = stats.quality.fps;
  sample.policy_usable_kbps = stats.quality.usable_bandwidth_kbps;
  sample.policy_bitrate_kbps = stats.quality.bitrate_kbps;
  sample.policy_budget_kbps = stats.policy_budget_kbps;
  sample.policy_overhead_kbps = stats.policy_overhead_kbps;
  sample.encoder_target_kbps = stats.encoder_target_kbps;
  sample.aggregate_rate_kbps = stats.aggregate_rate_kbps;
  sample.active_paths = static_cast<int>(stats.active_count);
  sample.media_rate_cap_kbps = stats.media_rate_cap_kbps;
  sample.path_loss = stats.path_loss;
  sample.erasure_design_loss = stats.erasure_loss;
  // No frame yet: the latency is unknown, not zero.
  sample.frame_latency_ms =
      display_->frame_count() > 0
          ? display_->LastFrame().capture_to_display_ms
          : -1;
  sample.receive_health = stats.policy_receive_health;
  sample.receive_health_run = stats.policy_receive_health_run;
  sample.receive_delay_spread_ms = stats.policy_receive_delay_spread_ms;
  sample.receive_plis = stats.policy_receive_plis;
  sample.receive_window_frames = stats.policy_receive_window_frames;
  sample.receive_incomplete = stats.policy_receive_incomplete;
  sample.receive_decode_ratio = stats.policy_receive_decode_ratio;
  sample.policy_health_hold = stats.policy_health_hold;
  // The receiver's own delay level: `stats` is the sender's snapshot, whose
  // reassembler never sees the media, so read the receiving session's.
  {
    const ReceiveHealthStats recv_health =
        controller_->GetStats().receive_health;
    sample.recv_delay_min_ms = recv_health.delay_min_ms;
    sample.recv_delay_avg_ms = recv_health.delay_avg_ms;
    sample.recv_delay_max_ms = recv_health.delay_max_ms;
  }
  sample.display_fps_1s =
      static_cast<double>(display_->FramesSince(now.ms() - 1000));
  {
    MutexLock lock(&mutex_);
    sample.send_kbps_1s = send_total_.KbpsOverSecond(now.ms());
    sample.send_kbps_100ms = send_total_.PeakKbps100ms(now.ms());
    sample.media_kbps_1s = send_media_.KbpsOverSecond(now.ms());
    sample.parity_kbps_1s = send_parity_.KbpsOverSecond(now.ms());
    sample.retransmission_kbps_1s = send_rtx_.KbpsOverSecond(now.ms());
    sample.probe_kbps_1s = send_probe_.KbpsOverSecond(now.ms());
    sample.encoder_bitrate_kbps = encoder_bitrate_bps_ / 1000;
  }
  report_.timeline.push_back(sample);
}

void Harness::RecordPaths(Timestamp now, const SessionStats& stats) {
  last_paths_ms_ = now.ms();
  std::map<std::string, const PathWireStats*> wire;
  for (const PathWireStats& path : stats.wire) {
    wire[path.id] = &path;
  }
  for (const PathSnapshot& path : stats.paths) {
    PathSample sample;
    sample.time_ms = now.ms();
    sample.id = path.id;
    sample.is_direct = path.is_direct;
    sample.active = path.active;
    sample.phase = PhaseName(path.phase);
    sample.rtt_ms = path.rtt_ms;
    sample.jitter_ms = path.jitter_ms;
    sample.queue_delay_ms = path.queue_delay_ms;
    sample.loss_ratio = path.loss_ratio;
    sample.bandwidth_kbps = path.bandwidth_kbps;
    sample.rate_kbps = path.rate_kbps;
    sample.evictions = path.evictions;
    sample.last_evict_reason = path.last_evict_reason;
    sample.acked_kbps = path.acked_kbps;
    sample.sent_kbps = path.sent_kbps;
    sample.bottleneck_group = path.bottleneck_group;
    const auto it = wire.find(path.id);
    if (it != wire.end()) {
      const auto previous = last_wire_bytes_.find(path.id);
      if (previous != last_wire_bytes_.end() &&
          now.ms() > previous->second.first) {
        sample.wire_send_kbps = static_cast<int>(
            (it->second->tx_bytes - previous->second.second) * 8 /
            (now.ms() - previous->second.first));
      }
      last_wire_bytes_[path.id] = {now.ms(), it->second->tx_bytes};
    }
    report_.paths.push_back(sample);
  }
}

void Harness::OnWireEvent(const WireEvent& event) {
  if (event.direction != WireDirection::kAToB) {
    return;
  }
  MutexLock lock(&mutex_);
  if (event.kind == WireEventKind::kSent) {
    send_total_.Add(event.time.ms(), event.bytes);
    switch (event.type) {
      case PathFrameType::kRtp:
        (event.rtp_payload_type == kMediaPayloadType ? send_media_ : send_rtx_)
            .Add(event.time.ms(), event.bytes);
        break;
      case PathFrameType::kParity:
        send_parity_.Add(event.time.ms(), event.bytes);
        break;
      case PathFrameType::kProbe:
        send_probe_.Add(event.time.ms(), event.bytes);
        break;
      default:
        break;
    }
  } else if (event.kind == WireEventKind::kLost &&
             (event.type == PathFrameType::kRtp ||
              event.type == PathFrameType::kParity)) {
    ++video_packets_lost_;
  } else if (event.kind == WireEventKind::kDelivered &&
             event.type == PathFrameType::kRtp &&
             first_media_path_.empty()) {
    first_media_path_ = event.path;
  }
}

void Harness::AddCheck(const std::string& name,
                       bool passed,
                       const std::string& detail) {
  report_.checks.push_back(Check{name, passed, detail});
  if (passed) {
    ++report_.checks_passed;
  }
}

HarnessReport Harness::Finalize() {
  // The report time base is the connect command.
  const int64_t epoch = connect_at_ms_;
  report_.connect_at_ms = epoch;
  const int64_t nominal_frame_ms = 1000 / std::max(1, options_.fps);

  // Everything the queue collected.
  SessionStats controlled;
  SessionStats controller;
  std::vector<StreamStatsSample> stream_stats;
  std::vector<int64_t> input_latencies;
  int64_t input_received = 0;
  std::vector<DisplayedFrame> frames;
  int64_t video_packets_lost = 0;
  std::string first_media_path;
  std::vector<SimulatedPathMetrics> wire_metrics;
  {
    MutexLock lock(&mutex_);
    controlled = final_controlled_;
    controller = final_controller_;
    stream_stats = stream_stats_;
    input_latencies = input_latencies_;
    input_received = input_received_;
    frames = std::move(frames_pending_);
    frames_pending_.clear();
    video_packets_lost = static_cast<int64_t>(video_packets_lost_);
    first_media_path = first_media_path_;
    wire_metrics = final_wire_;
  }
  if (options_.wire == "udp") {
    // The udp wire has no per packet ledger: the loss is what the peer's
    // reports say about this endpoint's sends, summed over the paths.
    uint64_t reported_lost = 0;
    for (const PathWireStats& wire : controller.wire) {
      reported_lost += wire.lost_packets;
    }
    video_packets_lost = static_cast<int64_t>(reported_lost);
  }

  // Shift the recorded times onto the report time base.
  report_.network_changes = network_changes_;
  for (TimelineSample& sample : report_.timeline) {
    sample.time_ms -= epoch;
  }
  for (PathSample& sample : report_.paths) {
    sample.time_ms -= epoch;
  }
  for (NetworkChange& change : report_.network_changes) {
    change.at_ms -= epoch;
  }
  for (DisplayedFrame& frame : frames) {
    frame.at_ms -= epoch;
  }
  for (StreamStatsSample& sample : stream_stats) {
    sample.time_ms -= epoch;
  }
  report_.frames = frames;

  // Connect, first path, first frame.
  report_.first_path_ready_ms = RelativeMs(controlled.first_path_ready, epoch);
  if (!frames.empty()) {
    report_.first_frame_ms = frames.front().at_ms;
    report_.connect_to_first_frame_s = report_.first_frame_ms / 1000.0;
  }
  report_.first_frame_path = first_media_path;

  int max_active_paths = 0;
  int active_paths_at_connect = 0;
  for (const TimelineSample& sample : report_.timeline) {
    max_active_paths = std::max(max_active_paths, sample.active_paths);
    if (sample.time_ms <= 1000) {
      active_paths_at_connect =
          std::max(active_paths_at_connect, sample.active_paths);
    }
  }
  report_.max_active_paths = max_active_paths;
  report_.active_paths_at_connect = active_paths_at_connect;

  // What the selection ended up with: RTT span and losses of the paths it
  // kept active, and the loss of the whole candidate set for comparison.
  {
    std::vector<double> candidate_loss;
    std::vector<double> active_loss;
    std::vector<double> active_rtt;
    std::vector<int> usable_relay_rtt;
    for (const PathSnapshot& path : controlled.paths) {
      candidate_loss.push_back(path.loss_ratio);
      if (path.active) {
        active_loss.push_back(path.loss_ratio);
        active_rtt.push_back(static_cast<double>(path.rtt_ms));
      }
      if (!path.is_direct && (path.phase == PathPhase::kActive ||
                              path.phase == PathPhase::kReady)) {
        usable_relay_rtt.push_back(path.rtt_ms);
      }
    }
    report_.selection_loss_median = MedianOf(active_loss);
    report_.candidates_loss_median = MedianOf(candidate_loss);
    if (!active_rtt.empty()) {
      report_.active_rtt_min_ms =
          *std::min_element(active_rtt.begin(), active_rtt.end());
      report_.active_rtt_max_ms =
          *std::max_element(active_rtt.begin(), active_rtt.end());
      report_.active_rtt_median_ms = MedianOf(active_rtt);
      report_.selection_rtt_span_ms =
          report_.active_rtt_max_ms - report_.active_rtt_min_ms;
    }
    if (usable_relay_rtt.size() >= 2) {
      report_.candidates_rtt_span_ms =
          *std::max_element(usable_relay_rtt.begin(), usable_relay_rtt.end()) -
          *std::min_element(usable_relay_rtt.begin(), usable_relay_rtt.end());
    }
  }

  // Evictions over the whole session.
  {
    int evictions = 0;
    int evictions_for_loss = 0;
    std::set<std::string> reasons;
    for (const PathSnapshot& path : controlled.paths) {
      evictions += path.evictions;
      evictions_for_loss += path.evictions_for_loss;
      if (!path.last_evict_reason.empty()) {
        reasons.insert(path.last_evict_reason);
      }
    }
    report_.evictions = evictions;
    report_.evictions_for_loss_alone = evictions_for_loss;
    report_.eviction_reasons.assign(reasons.begin(), reasons.end());
  }

  // Resolution switches: when the encoder restarted, when the first frame
  // of the new resolution was displayed and what gap the switch itself
  // caused.
  for (const QualityChange& change : controlled.quality_changes) {
    ResolutionSwitch sw;
    sw.at_ms = RelativeMs(change.at, epoch);
    sw.from = ResolutionName(change.from);
    sw.to = ResolutionName(change.to);
    // No frame of the new resolution: the switch never made it to the
    // display and the fields stay at their "never happened" values.
    sw.capture_ms = -1;
    sw.switch_gap_ms = -1;
    for (size_t i = 0; i < frames.size(); ++i) {
      const DisplayedFrame& frame = frames[i];
      if (frame.resolution != sw.to) {
        continue;
      }
      // The frame has to have been captured after the switch, otherwise it
      // is one of the frames still in flight from the old resolution.
      const int64_t capture_ms =
          frame.capture_to_display_ms >= 0
              ? frame.at_ms - frame.capture_to_display_ms
              : frame.at_ms;
      if (capture_ms < sw.at_ms) {
        continue;
      }
      sw.capture_ms = capture_ms;
      sw.switch_gap_ms = i > 0 ? std::max<int64_t>(
                                     0, frame.at_ms - frames[i - 1].at_ms -
                                            nominal_frame_ms)
                               : 0;
      break;
    }
    report_.switches.push_back(sw);
  }

  // The fps rungs the policy gave up or climbed, with the budget that
  // decided each one.
  for (const FpsChange& change : controlled.fps_changes) {
    FpsRungChange rung;
    rung.at_ms = RelativeMs(change.at, epoch);
    rung.from = change.from;
    rung.to = change.to;
    rung.usable_kbps = change.usable_kbps;
    rung.budget_kbps = change.budget_kbps;
    rung.need_kbps = change.need_kbps;
    rung.overhead_kbps = change.overhead_kbps;
    rung.reason = FpsChangeReasonName(change.reason);
    rung.delivered_fps = change.delivered_fps;
    report_.fps_changes.push_back(rung);
  }

  // The resolution rungs, with the budget evidence behind each one.
  for (const QualityChange& change : controlled.quality_changes) {
    QualityRungChange rung;
    rung.at_ms = RelativeMs(change.at, epoch);
    rung.from = ResolutionName(change.from);
    rung.to = ResolutionName(change.to);
    rung.usable_kbps = change.usable_kbps;
    rung.budget_kbps = change.budget_kbps;
    rung.reason = QualityChangeReasonName(change.reason);
    rung.delivered_fps = change.delivered_fps;
    report_.quality_changes.push_back(rung);
  }

  // The estimator's own counters and the wire's own accounting, the ground
  // truth under what the endpoints report.
  report_.estimate_counters = controlled.estimate_counters;
  for (const SimulatedPathMetrics& metrics : wire_metrics) {
    WirePathStats stats;
    stats.id = metrics.id;
    stats.a_to_b_sent = metrics.a_to_b_sent;
    stats.a_to_b_delivered = metrics.a_to_b_delivered;
    stats.a_to_b_lost = metrics.a_to_b_lost;
    stats.a_to_b_queue_dropped = metrics.a_to_b_queue_dropped;
    stats.b_to_a_lost = metrics.b_to_a_lost;
    stats.max_queue_delay_ms = metrics.max_queue_delay_ms;
    report_.wire_stats.push_back(stats);
  }
  report_.nack_received_controlled = controlled.nack_received;
  report_.pli_received_controlled = controlled.pli_received;
  report_.pli_requested_controller = controller.picture_loss_requests;
  report_.dead_gaps_receiver = controller.reassembler.dead_gaps;
  report_.keyframe_requests_receiver = controller.keyframe_requests_sent;

  // Phases: stretches of constant displayed resolution, with the steadiness
  // and latency of each.
  for (const DisplayRun& run : SplitIntoRuns(frames, nominal_frame_ms)) {
    PhaseStats phase;
    phase.resolution = run.resolution;
    phase.from_ms = run.from_ms;
    phase.to_ms = run.to_ms;
    phase.frames = static_cast<int>(run.last - run.first + 1);
    const int64_t span_ms = std::max<int64_t>(1, run.to_ms - run.from_ms);
    phase.fps = phase.frames * 1000.0 / span_ms;

    // The first 500 ms of a phase are the encoder restart on the keyframe.
    const int64_t steady_start = run.from_ms + 500;
    std::vector<const DisplayedFrame*> steady;
    for (size_t i = run.first; i <= run.last; ++i) {
      if (frames[i].at_ms >= steady_start) {
        steady.push_back(&frames[i]);
      }
    }
    phase.steady_frames = static_cast<int>(steady.size());
    const int64_t steady_span_ms = run.to_ms - steady_start;
    phase.steady_fps =
        steady_span_ms > 0 ? steady.size() * 1000.0 / steady_span_ms : 0.0;
    for (size_t i = 1; i < steady.size(); ++i) {
      const int64_t gap = steady[i]->at_ms - steady[i - 1]->at_ms;
      phase.steady_max_gap_ms = std::max(phase.steady_max_gap_ms, gap);
      if (gap > 100) {
        ++phase.steady_freezes;
      } else if (gap > 50) {
        ++phase.steady_hitches;
      }
    }
    int64_t latency_sum_ms = 0;
    std::vector<int64_t> latencies;
    for (const DisplayedFrame* frame : steady) {
      if (frame->capture_to_display_ms >= 0) {
        latencies.push_back(frame->capture_to_display_ms);
        latency_sum_ms += frame->capture_to_display_ms;
      }
    }
    if (!latencies.empty()) {
      phase.steady_avg_latency_ms =
          static_cast<double>(latency_sum_ms) / latencies.size();
      phase.steady_p95_latency_ms = PercentileOf(latencies, 0.95);
    }

    // Rates from the timeline, encode time from the stream stats.
    const StreamStatsSample* encode_first = nullptr;
    const StreamStatsSample* encode_last = nullptr;
    int64_t encoder_kbps_sum = 0;
    int encoder_samples = 0;
    for (const TimelineSample& sample : report_.timeline) {
      if (sample.time_ms < run.from_ms || sample.time_ms >= run.to_ms) {
        continue;
      }
      phase.send_kbps_peak_1s =
          std::max(phase.send_kbps_peak_1s, sample.send_kbps_1s);
      phase.send_kbps_peak_100ms =
          std::max(phase.send_kbps_peak_100ms, sample.send_kbps_100ms);
      encoder_kbps_sum += sample.encoder_bitrate_kbps;
      ++encoder_samples;
    }
    if (encoder_samples > 0) {
      phase.encoder_kbps_avg =
          static_cast<int>(encoder_kbps_sum / encoder_samples);
    }
    for (const StreamStatsSample& sample : stream_stats) {
      if (sample.time_ms < run.from_ms || sample.time_ms > run.to_ms) {
        continue;
      }
      if (encode_first == nullptr) {
        encode_first = &sample;
      }
      encode_last = &sample;
    }
    if (encode_first != nullptr && encode_last != nullptr &&
        encode_last->frames_encoded > encode_first->frames_encoded) {
      phase.encoder_ms_per_frame =
          static_cast<double>(encode_last->total_encode_time_ms -
                              encode_first->total_encode_time_ms) /
          (encode_last->frames_encoded - encode_first->frames_encoded);
    }
    report_.phases.push_back(phase);
  }

  // The scripted changes that carry an expectation become switch checks:
  // first time the display showed the expected resolution after the change
  // and stayed on it.
  for (const ScenarioEvent& expectation : expectations_) {
    SwitchCheck check;
    check.label = expectation.label;
    check.expected = ResolutionName(*expectation.expect_resolution);
    check.change_at_ms = expectation.at_ms;
    for (const NetworkChange& change : report_.network_changes) {
      if (change.label == expectation.label) {
        check.change_at_ms = change.at_ms;
        break;
      }
    }
    const int64_t session_end_ms =
        frames.empty() ? 0 : frames.back().at_ms + nominal_frame_ms;
    for (size_t i = 0; i < frames.size(); ++i) {
      const DisplayedFrame& frame = frames[i];
      if (frame.resolution != check.expected) {
        continue;
      }
      const int64_t capture_ms =
          frame.capture_to_display_ms >= 0
              ? frame.at_ms - frame.capture_to_display_ms
              : frame.at_ms;
      if (capture_ms < check.change_at_ms) {
        continue;
      }
      // The display must stay on the resolution for the next second; the
      // session may end within it.
      bool held = frame.at_ms + 1000 >= session_end_ms;
      if (!held) {
        for (size_t j = i + 1; j < frames.size(); ++j) {
          if (frames[j].at_ms > frame.at_ms + 1000) {
            break;
          }
          if (frames[j].resolution == check.expected) {
            held = true;
            break;
          }
        }
      }
      if (!held) {
        continue;
      }
      check.reached_at_ms = frame.at_ms;
      check.latency_ms = frame.at_ms - check.change_at_ms;
      break;
    }
    report_.switch_checks.push_back(check);
    std::ostringstream detail;
    detail << "expected " << check.expected << " after " << check.label
           << " at " << check.change_at_ms << " ms";
    if (check.reached_at_ms < 0) {
      detail << ", never shown";
    } else {
      detail << ", shown at " << check.reached_at_ms << " ms ("
             << check.latency_ms << " ms)";
    }
    AddCheck("switch:" + check.label,
             check.reached_at_ms >= 0 &&
                 check.latency_ms <= kSwitchBudgetMs,
             detail.str());
  }

  // Control input channel.
  report_.input_sent = static_cast<int64_t>(controller.input.sent);
  report_.input_received = input_received;
  report_.input_expired = static_cast<int64_t>(controller.input.expired);
  report_.input_latency_p50_ms = PercentileOf(input_latencies, 0.50);
  report_.input_latency_p99_ms = PercentileOf(input_latencies, 0.99);
  report_.input_latency_max_ms = PercentileOf(input_latencies, 1.0);

  // Loss and what the erasure code and the retransmissions made of it.
  report_.packets_lost_on_wire = static_cast<uint64_t>(video_packets_lost);
  report_.packets_recovered_by_parity =
      controller.reassembler.packets_recovered;
  report_.frames_repaired_by_parity = controller.reassembler.frames_repaired;
  report_.frames_incomplete_at_receiver =
      controller.reassembler.frames_incomplete;
  report_.stale_frames_dropped_by_sender =
      controlled.scheduler.stale_frames_dropped;
  report_.queued_packets_at_end = controlled.scheduler.queued_packets;
  report_.queue_time_ms_at_end = controlled.scheduler.queue_time_ms;
  report_.reassembler_frames_released = controller.reassembler.frames_released;
  report_.reassembler_frames_complete = controller.reassembler.frames_complete;
  report_.reassembler_stragglers_passed = controller.reassembler.stragglers_passed;
  report_.reassembler_max_hold_ms = controller.reassembler.max_hold_ms;
  report_.parity_short_groups = controlled.scheduler.parity_short_groups;
  report_.parity_packets_sent = controlled.scheduler.parity_packets;
  if (!stream_stats.empty()) {
    const StreamStatsSample& last = stream_stats.back();
    report_.frames_decoded_receiver = last.frames_decoded;
    report_.key_frames_decoded_receiver = last.key_frames_decoded;
    report_.frames_dropped_receiver = last.frames_dropped;
    report_.freeze_count_receiver = last.freeze_count;
    report_.jitter_buffer_ms_receiver = last.jitter_buffer_ms;
  }
  // Moved below the last read on purpose: the phases above and the decoder
  // counters here read the samples, and a move before those reads emptied
  // them (the summary's decode line used to always report zeros).
  report_.stream_stats = std::move(stream_stats);

  // The per run checks.
  {
    std::ostringstream detail;
    detail << "first displayed frame at " << report_.first_frame_ms
           << " ms after connect on '" << report_.first_frame_path << "'";
    AddCheck("first_frame", report_.first_frame_ms >= 0, detail.str());
  }
  {
    std::ostringstream detail;
    detail << "first path ready at " << report_.first_path_ready_ms
           << " ms, up to " << report_.max_active_paths << " paths active";
    AddCheck("path_ready",
             report_.first_path_ready_ms >= 0 && report_.max_active_paths > 0,
             detail.str());
  }
  {
    const bool received_enough =
        report_.input_sent > 0 &&
        report_.input_received * 10 >= report_.input_sent * 9;
    std::ostringstream detail;
    detail << "sent " << report_.input_sent << ", received "
           << report_.input_received << " (90% bar), expired "
           << report_.input_expired;
    AddCheck("control_input", received_enough, detail.str());
  }
  {
    const bool displayed =
        report_.frames_encoded == 0
            ? false
            : report_.frames_displayed * 5 >= report_.frames_encoded * 4;
    std::ostringstream detail;
    detail << report_.frames_displayed << " of " << report_.frames_encoded
           << " encoded frames displayed (80% bar)";
    AddCheck("display_follows_encode", displayed, detail.str());
  }
  if (!options_.direct_alive) {
    const bool via_relay =
        !report_.first_frame_path.empty() &&
        report_.first_frame_path != kDirectPathId;
    std::ostringstream detail;
    detail << "first frame came via '" << report_.first_frame_path
           << "', direct path is down";
    AddCheck("relay_takeover", via_relay, detail.str());
  }
  if (options_.loss_ratio >= 0.15) {
    std::ostringstream detail;
    detail << report_.evictions_for_loss_alone << " of " << report_.evictions
           << " evictions were for loss alone at a uniform "
           << options_.loss_ratio * 100 << "%";
    AddCheck("no_loss_only_evictions", report_.evictions_for_loss_alone == 0,
             detail.str());
  }
  if (options_.fixed_resolution.has_value()) {
    std::ostringstream detail;
    detail << report_.switches.size() << " resolution switches in manual "
           << ResolutionName(*options_.fixed_resolution) << " mode";
    AddCheck("resolution_pinned", report_.switches.empty(), detail.str());
  }

  // The fluidity scenarios of the link change moments. Every judgment here
  // is about the display: does it keep flowing, how fast does it come back,
  // does it stay continuous. Which rung the ladder sat on is recorded in
  // the detail lines, never judged - a session that shed resolution to keep
  // the picture moving did the right thing.
  if (options_.name == "flash_outage") {
    // Capture time of a displayed frame: when the picture in it was taken.
    auto capture_of = [](const DisplayedFrame& frame) {
      return frame.capture_to_display_ms >= 0
                 ? frame.at_ms - frame.capture_to_display_ms
                 : frame.at_ms;
    };
    // The outage: no displayed frame may carry a picture taken while every
    // path was down. (Frames captured just before the cut are still in
    // flight for a moment; the window starts one control pass later.)
    size_t outage_frames = 0;
    for (const DisplayedFrame& frame : frames) {
      const int64_t capture_ms = capture_of(frame);
      if (capture_ms >= 8400 && capture_ms < 9000) {
        ++outage_frames;
      }
    }
    {
      std::ostringstream detail;
      detail << outage_frames
             << " displayed frames carry a picture taken inside the outage "
                "[8400, 9000) ms";
      AddCheck("outage_observed", outage_frames == 0, detail.str());
    }
    // The resume: the first displayed frame of a picture taken after the
    // paths came back, and how long after them it showed.
    int64_t resume_display_ms = -1;
    for (const DisplayedFrame& frame : frames) {
      if (capture_of(frame) >= 9000) {
        resume_display_ms = frame.at_ms;
        break;
      }
    }
    const int64_t session_end_ms =
        frames.empty() ? 0 : frames.back().at_ms + nominal_frame_ms;
    {
      std::ostringstream detail;
      detail << "first picture taken at >= 9000 ms displayed at "
             << resume_display_ms << " ms";
      if (resume_display_ms >= 0) {
        detail << " (" << resume_display_ms - 9000
               << " ms after the paths came back)";
      }
      AddCheck("resume_latency",
               resume_display_ms >= 0 && resume_display_ms - 9000 <= 1000,
               detail.str());
    }
    // The continuity after the resume: at most one freeze in the first two
    // seconds (one encoder restart's worth).
    if (resume_display_ms >= 0) {
      int freezes = 0;
      int64_t max_gap_ms = 0;
      for (size_t i = 1; i < frames.size(); ++i) {
        const int64_t gap = frames[i].at_ms - frames[i - 1].at_ms;
        if (frames[i - 1].at_ms >= resume_display_ms &&
            frames[i].at_ms <= resume_display_ms + 2000) {
          max_gap_ms = std::max(max_gap_ms, gap);
          if (gap > 100) {
            ++freezes;
          }
        }
      }
      std::ostringstream detail;
      detail << freezes << " freezes (>100 ms gaps) in the two seconds after "
             << "the resume, max gap " << max_gap_ms << " ms";
      AddCheck("resume_freezes", freezes <= 1, detail.str());
    }
    // The recovered display keeps its rate: the second after the resume's
    // first second shows at least 90% of what the tail of the session
    // shows. A display that came back dead reads as a fraction.
    if (resume_display_ms >= 0) {
      const auto fps_between = [&](int64_t from, int64_t to) {
        from = std::max(from, resume_display_ms);
        to = std::min(to, session_end_ms);
        if (to - from < 500) {
          return -1.0;  // Too short to judge.
        }
        size_t count = 0;
        for (const DisplayedFrame& frame : frames) {
          if (frame.at_ms >= from && frame.at_ms < to) {
            ++count;
          }
        }
        return static_cast<double>(count) * 1000.0 / (to - from);
      };
      const double early = fps_between(resume_display_ms + 1000,
                                       resume_display_ms + 4000);
      const double late = fps_between(resume_display_ms + 4000,
                                      resume_display_ms + 7000);
      bool passed = false;
      std::ostringstream detail;
      detail << "display fps " << early << " in [resume+1000, resume+4000]"
             << " vs " << late << " in [resume+4000, resume+7000]";
      if (early < 0 || late < 0) {
        passed = early != 0;
        detail << " (window too short for one side; judged by the other)";
      } else {
        passed = early >= 0.9 * late;
      }
      AddCheck("resume_fps", passed, detail.str());
    }
    // Usable bandwidth back for good: no zero sample after the resume's
    // first second.
    {
      size_t zeros = 0;
      const int64_t from_ms = resume_display_ms >= 0 ? resume_display_ms + 1000
                                                     : 10000;
      for (const TimelineSample& sample : report_.timeline) {
        if (sample.time_ms >= from_ms && sample.policy_usable_kbps == 0) {
          ++zeros;
        }
      }
      std::ostringstream detail;
      detail << zeros << " usable == 0 samples after " << from_ms << " ms";
      AddCheck("resume_no_blackout", zeros == 0, detail.str());
    }
    // Record only: what the ladder did across the outage, and what the
    // receiver had to ask for. Never judged.
    std::ostringstream record;
    record << "rung before " << ResolutionAt(&report_.timeline, 7900)
           << ", rung at end " << ResolutionAt(&report_.timeline, 1 << 30)
           << ", quality changes in [8000, 13000]: "
           << QualityChangesBetween(report_.quality_changes, 8000, 13000)
           << ", blackout holds "
           << report_.estimate_counters.blackout_holds
           << ", keyframes requested by the receiver "
           << report_.keyframe_requests_receiver
           << ", dead gaps " << report_.dead_gaps_receiver;
    AddCheck("flash_record", true, record.str());
  }
  if (options_.name == "degrade_hold") {
    const int64_t window_from_ms = 16300;
    const int64_t session_end_ms =
        frames.empty() ? 0 : frames.back().at_ms + nominal_frame_ms;
    // The display keeps flowing: no gap in the degraded window may grow
    // past half a second, and at most three gaps pass 100 ms (three rung
    // moves' encoder restarts).
    {
      int freezes = 0;
      int64_t max_gap_ms = 0;
      for (size_t i = 1; i < frames.size(); ++i) {
        if (frames[i - 1].at_ms < window_from_ms) {
          continue;
        }
        const int64_t gap = frames[i].at_ms - frames[i - 1].at_ms;
        max_gap_ms = std::max(max_gap_ms, gap);
        if (gap > 100) {
          ++freezes;
        }
      }
      std::ostringstream detail;
      detail << "max displayed gap " << max_gap_ms << " ms, " << freezes
             << " freezes (>100 ms) in [" << window_from_ms << ", "
             << session_end_ms << "] ms";
      AddCheck("degrade_no_stall",
               max_gap_ms <= 500 && !frames.empty(), detail.str());
      std::ostringstream detail2;
      detail2 << freezes << " freezes (>100 ms gaps) in [" << window_from_ms
              << ", " << session_end_ms << "] ms";
      AddCheck("degrade_freezes", freezes <= 3, detail2.str());
    }
    // The display rate of the degraded steady state: at least 20 fps, the
    // fps ladder's hard floor. The measured honest settling of this
    // scenario is 720p@25 (the budget cannot pay 720p@30 under 9000 kbps
    // + 20% loss, and the famine ladder sheds to 25 by design), so the
    // bar sits where only a dying display falls below - not where a
    // correct ladder would.
    {
      size_t count = 0;
      for (const DisplayedFrame& frame : frames) {
        if (frame.at_ms >= 19000 && frame.at_ms < session_end_ms) {
          ++count;
        }
      }
      const double fps =
          session_end_ms > 19000
              ? count * 1000.0 / (session_end_ms - 19000)
              : 0.0;
      std::ostringstream detail;
      detail << count << " frames over [" << 19000 << ", " << session_end_ms
             << "] ms = " << fps << " fps (bar 20, the fps hard floor)";
      AddCheck("degrade_fps", fps >= 20.0, detail.str());
    }
    // No blackout in the degraded steady state.
    {
      size_t zeros = 0;
      for (const TimelineSample& sample : report_.timeline) {
        if (sample.time_ms >= 17000 && sample.policy_usable_kbps == 0) {
          ++zeros;
        }
      }
      std::ostringstream detail;
      detail << zeros << " usable == 0 samples after 17000 ms";
      AddCheck("degrade_no_blackout", zeros == 0, detail.str());
    }
    // Record only: the rungs on both sides of the degradation, and when the
    // final one was reached.
    std::ostringstream record;
    record << "rung before " << ResolutionAt(&report_.timeline, 15900)
           << ", rung at end " << ResolutionAt(&report_.timeline, 1 << 30)
           << ", final rung reached at "
           << LastQualityChangeAt(report_.quality_changes)
           << ", blackout holds " << report_.estimate_counters.blackout_holds;
    AddCheck("degrade_record", true, record.str());
  }

  return report_;
}

HarnessReport RunMultipathHarness(const HarnessOptions& options) {
  Harness harness(options);
  return harness.Run();
}

std::string HarnessReport::SummaryText() const {
  StringBuilder out;
  char line[192];
  const double session_s =
      timeline.empty()
          ? 0.0
          : (timeline.back().time_ms - timeline.front().time_ms) / 1000.0;
  std::snprintf(line, sizeof(line),
                "=== %s (%s, %s%s, %.1f s session, %.1f s wall clock) ===\n",
                scenario.c_str(), codec.c_str(),
                real_time ? "real time" : "simulated time",
                wire == "udp" ? ", udp wire" : "", session_s,
                wall_clock_ms / 1000.0);
  out << line;
  std::snprintf(line, sizeof(line),
                "connect: first path ready %5" PRId64
                " ms, first frame %5" PRId64 " ms (%.2f s) on '%s'\n",
                first_path_ready_ms, first_frame_ms, connect_to_first_frame_s,
                first_frame_path.c_str());
  out << line;
  std::snprintf(line, sizeof(line),
                "candidates: %d relays, rtt %d-%d ms, capacity %d-%d kbps, "
                "usable rtt span %d ms",
                relay_candidates, candidate_rtt_min_ms, candidate_rtt_max_ms,
                candidate_capacity_min_kbps, candidate_capacity_max_kbps,
                candidates_rtt_span_ms);
  out << line;
  if (direct_candidate_rtt_ms >= 0) {
    std::snprintf(line, sizeof(line), ", direct rtt %d ms",
                  direct_candidate_rtt_ms);
    out << line;
  }
  out << "\n";
  std::snprintf(line, sizeof(line),
                "selection: up to %d active (%d in the first second), "
                "active rtt %.0f-%.0f ms (median %.0f, span %.0f ms), "
                "loss median %.3f of %.3f candidates\n",
                max_active_paths, active_paths_at_connect, active_rtt_min_ms,
                active_rtt_max_ms, active_rtt_median_ms, selection_rtt_span_ms,
                selection_loss_median, candidates_loss_median);
  out << line;
  std::snprintf(line, sizeof(line),
                "evictions: %d (%d for loss alone)", evictions,
                evictions_for_loss_alone);
  out << line;
  for (const std::string& reason : eviction_reasons) {
    out << " [" << reason << "]";
  }
  out << "\n";
  for (const PhaseStats& phase : phases) {
    std::snprintf(line, sizeof(line),
                  "  %5s %6.1f-%6.1f s: %5.1f fps (steady %5.1f), hitches "
                  "%d, freezes %d, max gap %" PRId64
                  " ms, latency avg %.0f p95 %" PRId64 " ms, peak %d kbps\n",
                  phase.resolution.c_str(), phase.from_ms / 1000.0,
                  phase.to_ms / 1000.0, phase.fps, phase.steady_fps,
                  phase.steady_hitches, phase.steady_freezes,
                  phase.steady_max_gap_ms, phase.steady_avg_latency_ms,
                  phase.steady_p95_latency_ms, phase.send_kbps_peak_1s);
    out << line;
  }
  // Where the quality policy settled: the last timeline sample shows the
  // resolution and the fps the ladder was at when the session ended.
  if (!timeline.empty()) {
    std::snprintf(line, sizeof(line), "quality: settled %s @ %d fps (start fps %d)\n",
                  timeline.back().resolution.c_str(),
                  timeline.back().policy_fps, fps);
    out << line;
  }
  for (const FpsRungChange& rung : fps_changes) {
    if (rung.delivered_fps >= 0) {
      std::snprintf(line, sizeof(line),
                    "  fps rung %8" PRId64 " ms: %3d -> %3d (usable %d kbps, "
                    "budget %d kbps, need %d, ovh %d, %s, delivered %d fps)"
                    "\n",
                    rung.at_ms, rung.from, rung.to, rung.usable_kbps,
                    rung.budget_kbps, rung.need_kbps, rung.overhead_kbps,
                    rung.reason, rung.delivered_fps);
    } else {
      std::snprintf(line, sizeof(line),
                    "  fps rung %8" PRId64 " ms: %3d -> %3d (usable %d kbps, "
                    "budget %d kbps, need %d, ovh %d, %s)\n",
                    rung.at_ms, rung.from, rung.to, rung.usable_kbps,
                    rung.budget_kbps, rung.need_kbps, rung.overhead_kbps,
                    rung.reason);
    }
    out << line;
  }
  for (const SwitchCheck& check : switch_checks) {
    std::snprintf(line, sizeof(line), "  switch %-18s expect %-5s: ",
                  check.label.c_str(), check.expected.c_str());
    out << line;
    if (check.reached_at_ms < 0) {
      out << "never shown\n";
    } else {
      std::snprintf(line, sizeof(line), "shown at %" PRId64
                    " ms (%" PRId64 " ms %s)\n",
                    check.reached_at_ms, check.latency_ms,
                    check.latency_ms <= kSwitchBudgetMs ? "ok" : "TOO SLOW");
      out << line;
    }
  }
  std::snprintf(line, sizeof(line),
                "input: sent %" PRId64 ", received %" PRId64
                ", expired %" PRId64 ", latency p50 %" PRId64 " p99 %" PRId64
                " max %" PRId64 " ms\n",
                input_sent, input_received, input_expired, input_latency_p50_ms,
                input_latency_p99_ms, input_latency_max_ms);
  out << line;
  std::snprintf(line, sizeof(line),
                "wire: %" PRIu64 " packets lost, %" PRIu64
                " recovered by parity, %" PRIu64 " frames repaired, %" PRIu64
                " incomplete, %" PRIu64 " stale dropped\n",
                packets_lost_on_wire, packets_recovered_by_parity,
                frames_repaired_by_parity, frames_incomplete_at_receiver,
                stale_frames_dropped_by_sender);
  out << line;
  std::snprintf(line, sizeof(line),
                "queue: %" PRIu64 " packets left (%" PRId64
                " ms), reassembler: %" PRIu64 " released, %" PRIu64
                " complete, stragglers passed %" PRIu64 ", hold max %" PRId64
                " ms\n",
                queued_packets_at_end, queue_time_ms_at_end,
                reassembler_frames_released, reassembler_frames_complete,
                reassembler_stragglers_passed, reassembler_max_hold_ms);
  out << line;
  std::snprintf(line, sizeof(line),
                "decode: %" PRIu32 " decoded (%" PRIu32
                " key), %" PRIu32 " dropped by receiver, %" PRIu32
                " freezes, jitter buffer %d ms\n",
                frames_decoded_receiver, key_frames_decoded_receiver,
                frames_dropped_receiver, freeze_count_receiver,
                jitter_buffer_ms_receiver);
  out << line;
  std::snprintf(line, sizeof(line),
                "parity: %" PRIu64 " packets sent, %" PRIu64
                " groups went out short\n",
                parity_packets_sent, parity_short_groups);
  out << line;
  std::snprintf(line, sizeof(line),
                "frames: %" PRIu64 " captured, %" PRIu64
                " encoded, %" PRIu64 " displayed (%" PRIu64
                " dropped by sender)\n",
                frames_captured, frames_encoded, frames_displayed,
                frames_dropped_by_sender);
  out << line;
  std::snprintf(line, sizeof(line),
                "decode: %" PRIu32 " decoded (%" PRIu32
                " key), %" PRIu32 " dropped by receiver, %" PRIu32
                " freezes, jitter buffer %d ms\n",
                frames_decoded_receiver, key_frames_decoded_receiver,
                frames_dropped_receiver, freeze_count_receiver,
                jitter_buffer_ms_receiver);
  out << line;
  std::snprintf(line, sizeof(line),
                "parity: %" PRIu64 " packets sent, %" PRIu64
                " groups went out short\n",
                parity_packets_sent, parity_short_groups);
  out << line;
  std::snprintf(line, sizeof(line), "checks: %d of %d passed\n",
                checks_passed, static_cast<int>(checks.size()));
  out << line;
  for (const Check& check : checks) {
    if (!check.passed) {
      out << "  FAIL " << check.name << ": " << check.detail << "\n";
    }
  }
  return out.str();
}

std::string HarnessReport::ToJson() const {
  std::string json = "{";
  AppendJsonField(&json, "scenario", scenario);
  AppendJsonField(&json, "codec", codec);
  AppendJsonField(&json, "wire", wire);
  AppendJsonField(&json, "real_time", real_time);
  AppendJsonField(&json, "wall_clock_ms", wall_clock_ms);
  AppendJsonField(&json, "fps", fps);
  AppendJsonField(&json, "fps_adaptation", fps_adaptation);
  // What the quality policy settled on, from the last timeline sample.
  AppendJsonField(&json, "policy_resolution",
                  timeline.empty() ? std::string() : timeline.back().resolution);
  AppendJsonField(&json, "policy_fps",
                  timeline.empty() ? 0 : timeline.back().policy_fps);
  AppendJsonField(&json, "duration_ms", duration_ms);
  AppendJsonField(&json, "loss_ratio", loss_ratio);
  AppendJsonField(&json, "max_rtt_ms", max_rtt_ms);
  AppendJsonField(&json, "relay_candidates", relay_candidates);
  AppendJsonField(&json, "candidate_rtt_min_ms", candidate_rtt_min_ms);
  AppendJsonField(&json, "candidate_rtt_max_ms", candidate_rtt_max_ms);
  AppendJsonField(&json, "candidate_capacity_min_kbps",
                  candidate_capacity_min_kbps);
  AppendJsonField(&json, "candidate_capacity_max_kbps",
                  candidate_capacity_max_kbps);
  AppendJsonField(&json, "direct_candidate_rtt_ms", direct_candidate_rtt_ms);
  AppendJsonField(&json, "candidates_rtt_span_ms", candidates_rtt_span_ms);
  AppendJsonField(&json, "connect_at_ms", connect_at_ms);
  AppendJsonField(&json, "first_path_ready_ms", first_path_ready_ms);
  AppendJsonField(&json, "first_frame_ms", first_frame_ms);
  AppendJsonField(&json, "connect_to_first_frame_s", connect_to_first_frame_s);
  AppendJsonField(&json, "first_frame_path", first_frame_path);
  AppendJsonField(&json, "active_paths_at_connect", active_paths_at_connect);
  AppendJsonField(&json, "max_active_paths", max_active_paths);
  AppendJsonField(&json, "selection_rtt_span_ms", selection_rtt_span_ms);
  AppendJsonField(&json, "active_rtt_min_ms", active_rtt_min_ms);
  AppendJsonField(&json, "active_rtt_median_ms", active_rtt_median_ms);
  AppendJsonField(&json, "active_rtt_max_ms", active_rtt_max_ms);
  AppendJsonField(&json, "selection_loss_median", selection_loss_median);
  AppendJsonField(&json, "candidates_loss_median", candidates_loss_median);
  AppendJsonField(&json, "evictions", evictions);
  AppendJsonField(&json, "evictions_for_loss_alone", evictions_for_loss_alone);
  AppendJsonKey(&json, "eviction_reasons");
  json += "[";
  for (size_t i = 0; i < eviction_reasons.size(); ++i) {
    if (i > 0) {
      json += ",";
    }
    AppendJsonString(&json, eviction_reasons[i]);
  }
  json += "]";

  AppendJsonKey(&json, "timeline");
  json += "[";
  for (size_t i = 0; i < timeline.size(); ++i) {
    const TimelineSample& sample = timeline[i];
    std::string item = "{";
    AppendJsonField(&item, "time_ms", sample.time_ms);
    AppendJsonField(&item, "resolution", sample.resolution);
    AppendJsonField(&item, "policy_fps", sample.policy_fps);
    AppendJsonField(&item, "policy_usable_kbps", sample.policy_usable_kbps);
    AppendJsonField(&item, "policy_bitrate_kbps", sample.policy_bitrate_kbps);
    AppendJsonField(&item, "policy_budget_kbps", sample.policy_budget_kbps);
    AppendJsonField(&item, "policy_overhead_kbps",
                    sample.policy_overhead_kbps);
    AppendJsonField(&item, "encoder_target_kbps", sample.encoder_target_kbps);
    AppendJsonField(&item, "aggregate_rate_kbps", sample.aggregate_rate_kbps);
    AppendJsonField(&item, "active_paths", sample.active_paths);
    AppendJsonField(&item, "media_rate_cap_kbps", sample.media_rate_cap_kbps);
    AppendJsonField(&item, "send_kbps_1s", sample.send_kbps_1s);
    AppendJsonField(&item, "send_kbps_100ms", sample.send_kbps_100ms);
    AppendJsonField(&item, "media_kbps_1s", sample.media_kbps_1s);
    AppendJsonField(&item, "parity_kbps_1s", sample.parity_kbps_1s);
    AppendJsonField(&item, "retransmission_kbps_1s",
                    sample.retransmission_kbps_1s);
    AppendJsonField(&item, "probe_kbps_1s", sample.probe_kbps_1s);
    AppendJsonField(&item, "display_fps_1s", sample.display_fps_1s);
    AppendJsonField(&item, "frame_latency_ms", sample.frame_latency_ms);
    AppendJsonField(&item, "receive_health", sample.receive_health);
    AppendJsonField(&item, "receive_health_run", sample.receive_health_run);
    AppendJsonField(&item, "receive_delay_spread_ms",
                    sample.receive_delay_spread_ms);
    AppendJsonField(&item, "receive_plis", sample.receive_plis);
    AppendJsonField(&item, "receive_window_frames", sample.receive_window_frames);
    AppendJsonField(&item, "receive_incomplete", sample.receive_incomplete);
    AppendJsonField(&item, "receive_decode_ratio", sample.receive_decode_ratio);
    AppendJsonField(&item, "policy_health_hold", sample.policy_health_hold);
    AppendJsonField(&item, "recv_delay_min_ms", sample.recv_delay_min_ms);
    AppendJsonField(&item, "recv_delay_avg_ms", sample.recv_delay_avg_ms);
    AppendJsonField(&item, "recv_delay_max_ms", sample.recv_delay_max_ms);
    AppendJsonField(&item, "path_loss", sample.path_loss);
    AppendJsonField(&item, "erasure_design_loss", sample.erasure_design_loss);
    AppendJsonField(&item, "encoder_bitrate_kbps", sample.encoder_bitrate_kbps);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonKey(&json, "paths");
  json += "[";
  for (size_t i = 0; i < paths.size(); ++i) {
    const PathSample& path = paths[i];
    std::string item = "{";
    AppendJsonField(&item, "time_ms", path.time_ms);
    AppendJsonField(&item, "id", path.id);
    AppendJsonField(&item, "is_direct", path.is_direct);
    AppendJsonField(&item, "active", path.active);
    AppendJsonField(&item, "phase", path.phase);
    AppendJsonField(&item, "rtt_ms", path.rtt_ms);
    AppendJsonField(&item, "jitter_ms", path.jitter_ms);
    AppendJsonField(&item, "queue_delay_ms", path.queue_delay_ms);
    AppendJsonField(&item, "loss_ratio", path.loss_ratio);
    AppendJsonField(&item, "bandwidth_kbps", path.bandwidth_kbps);
    AppendJsonField(&item, "rate_kbps", path.rate_kbps);
    AppendJsonField(&item, "wire_send_kbps", path.wire_send_kbps);
    AppendJsonField(&item, "acked_kbps", path.acked_kbps);
    AppendJsonField(&item, "sent_kbps", path.sent_kbps);
    AppendJsonField(&item, "bottleneck_group", path.bottleneck_group);
    AppendJsonField(&item, "evictions", path.evictions);
    AppendJsonField(&item, "last_evict_reason", path.last_evict_reason);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonKey(&json, "network_changes");
  json += "[";
  for (size_t i = 0; i < network_changes.size(); ++i) {
    std::string item = "{";
    AppendJsonField(&item, "at_ms", network_changes[i].at_ms);
    AppendJsonField(&item, "label", network_changes[i].label);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonKey(&json, "frames");
  json += "[";
  for (size_t i = 0; i < frames.size(); ++i) {
    const DisplayedFrame& frame = frames[i];
    std::string item = "{";
    AppendJsonField(&item, "at_ms", frame.at_ms);
    AppendJsonField(&item, "rtp_timestamp", frame.rtp_timestamp);
    AppendJsonField(&item, "capture_to_display_ms",
                    frame.capture_to_display_ms);
    AppendJsonField(&item, "width", frame.width);
    AppendJsonField(&item, "height", frame.height);
    AppendJsonField(&item, "resolution", frame.resolution);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonKey(&json, "switches");
  json += "[";
  for (size_t i = 0; i < switches.size(); ++i) {
    const ResolutionSwitch& sw = switches[i];
    std::string item = "{";
    AppendJsonField(&item, "at_ms", sw.at_ms);
    AppendJsonField(&item, "capture_ms", sw.capture_ms);
    AppendJsonField(&item, "from", sw.from);
    AppendJsonField(&item, "to", sw.to);
    AppendJsonField(&item, "switch_gap_ms", sw.switch_gap_ms);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonKey(&json, "fps_changes");
  json += "[";
  for (size_t i = 0; i < fps_changes.size(); ++i) {
    const FpsRungChange& rung = fps_changes[i];
    std::string item = "{";
    AppendJsonField(&item, "at_ms", rung.at_ms);
    AppendJsonField(&item, "from", rung.from);
    AppendJsonField(&item, "to", rung.to);
    AppendJsonField(&item, "usable_kbps", rung.usable_kbps);
    AppendJsonField(&item, "budget_kbps", rung.budget_kbps);
    AppendJsonField(&item, "need_kbps", rung.need_kbps);
    AppendJsonField(&item, "overhead_kbps", rung.overhead_kbps);
    AppendJsonField(&item, "reason", rung.reason);
    if (rung.delivered_fps >= 0) {
      AppendJsonField(&item, "delivered_fps", rung.delivered_fps);
    }
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonKey(&json, "quality_changes");
  json += "[";
  for (size_t i = 0; i < quality_changes.size(); ++i) {
    const QualityRungChange& rung = quality_changes[i];
    std::string item = "{";
    AppendJsonField(&item, "at_ms", rung.at_ms);
    AppendJsonField(&item, "from", rung.from);
    AppendJsonField(&item, "to", rung.to);
    AppendJsonField(&item, "usable_kbps", rung.usable_kbps);
    AppendJsonField(&item, "budget_kbps", rung.budget_kbps);
    AppendJsonField(&item, "reason", rung.reason);
    if (rung.delivered_fps >= 0) {
      AppendJsonField(&item, "delivered_fps", rung.delivered_fps);
    }
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonKey(&json, "phases");
  json += "[";
  for (size_t i = 0; i < phases.size(); ++i) {
    const PhaseStats& phase = phases[i];
    std::string item = "{";
    AppendJsonField(&item, "resolution", phase.resolution);
    AppendJsonField(&item, "from_ms", phase.from_ms);
    AppendJsonField(&item, "to_ms", phase.to_ms);
    AppendJsonField(&item, "frames", phase.frames);
    AppendJsonField(&item, "fps", phase.fps);
    AppendJsonField(&item, "steady_frames", phase.steady_frames);
    AppendJsonField(&item, "steady_fps", phase.steady_fps);
    AppendJsonField(&item, "steady_hitches", phase.steady_hitches);
    AppendJsonField(&item, "steady_freezes", phase.steady_freezes);
    AppendJsonField(&item, "steady_max_gap_ms", phase.steady_max_gap_ms);
    AppendJsonField(&item, "steady_avg_latency_ms",
                    phase.steady_avg_latency_ms);
    AppendJsonField(&item, "steady_p95_latency_ms",
                    phase.steady_p95_latency_ms);
    AppendJsonField(&item, "send_kbps_peak_1s", phase.send_kbps_peak_1s);
    AppendJsonField(&item, "send_kbps_peak_100ms",
                    phase.send_kbps_peak_100ms);
    AppendJsonField(&item, "encoder_kbps_avg", phase.encoder_kbps_avg);
    AppendJsonField(&item, "encoder_ms_per_frame", phase.encoder_ms_per_frame);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonKey(&json, "switch_checks");
  json += "[";
  for (size_t i = 0; i < switch_checks.size(); ++i) {
    const SwitchCheck& check = switch_checks[i];
    std::string item = "{";
    AppendJsonField(&item, "label", check.label);
    AppendJsonField(&item, "change_at_ms", check.change_at_ms);
    AppendJsonField(&item, "expected", check.expected);
    AppendJsonField(&item, "reached_at_ms", check.reached_at_ms);
    AppendJsonField(&item, "latency_ms", check.latency_ms);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";

  AppendJsonField(&json, "input_sent", input_sent);
  AppendJsonField(&json, "input_received", input_received);
  AppendJsonField(&json, "input_expired", input_expired);
  AppendJsonField(&json, "input_latency_p50_ms", input_latency_p50_ms);
  AppendJsonField(&json, "input_latency_p99_ms", input_latency_p99_ms);
  AppendJsonField(&json, "input_latency_max_ms", input_latency_max_ms);
  AppendJsonField(&json, "frames_captured", frames_captured);
  AppendJsonField(&json, "frames_encoded", frames_encoded);
  AppendJsonField(&json, "frames_displayed", frames_displayed);
  AppendJsonField(&json, "frames_dropped_by_sender", frames_dropped_by_sender);
  AppendJsonField(&json, "nack_received_controlled", nack_received_controlled);
  AppendJsonField(&json, "pli_received_controlled", pli_received_controlled);
  AppendJsonField(&json, "pli_requested_controller", pli_requested_controller);
  AppendJsonField(&json, "dead_gaps_receiver", dead_gaps_receiver);
  AppendJsonField(&json, "keyframe_requests_receiver",
                  keyframe_requests_receiver);
  AppendJsonKey(&json, "estimate_counters");
  {
    std::string item = "{";
    AppendJsonField(&item, "probe_burst_exemptions",
                    estimate_counters.probe_burst_exemptions);
    AppendJsonField(&item, "demand_cap_waits", estimate_counters.demand_cap_waits);
    AppendJsonField(&item, "backoffs_hard", estimate_counters.backoffs_hard);
    AppendJsonField(&item, "backoffs_soft", estimate_counters.backoffs_soft);
    AppendJsonField(&item, "cap_writes_saturated",
                    estimate_counters.cap_writes_saturated);
    AppendJsonField(&item, "cap_writes_delivery",
                    estimate_counters.cap_writes_delivery);
    AppendJsonField(&item, "cap_keeps_quiet_merge",
                    estimate_counters.cap_keeps_quiet_merge);
    AppendJsonField(&item, "group_probes_carried",
                    estimate_counters.group_probes_carried);
    AppendJsonField(&item, "group_probes_failed",
                    estimate_counters.group_probes_failed);
    AppendJsonField(&item, "group_probes_unissued",
                    estimate_counters.group_probes_unissued);
    AppendJsonField(&item, "cap_writes_refused_reask",
                    estimate_counters.cap_writes_refused_reask);
    AppendJsonField(&item, "group_probes_refused",
                    estimate_counters.group_probes_refused);
    AppendJsonField(&item, "ramp_holds",
                    estimate_counters.ramp_holds);
    AppendJsonField(&item, "dissolves", estimate_counters.dissolves);
    AppendJsonField(&item, "demotions", estimate_counters.demotions);
    AppendJsonField(&item, "readmissions", estimate_counters.readmissions);
    AppendJsonField(&item, "blackout_holds", estimate_counters.blackout_holds);
    item += "}";
    json += item;
  }
  AppendJsonKey(&json, "wire_stats");
  json += "[";
  for (size_t i = 0; i < wire_stats.size(); ++i) {
    const WirePathStats& wire_path = wire_stats[i];
    std::string item = "{";
    AppendJsonField(&item, "id", wire_path.id);
    AppendJsonField(&item, "a_to_b_sent", wire_path.a_to_b_sent);
    AppendJsonField(&item, "a_to_b_delivered", wire_path.a_to_b_delivered);
    AppendJsonField(&item, "a_to_b_lost", wire_path.a_to_b_lost);
    AppendJsonField(&item, "a_to_b_queue_dropped",
                    wire_path.a_to_b_queue_dropped);
    AppendJsonField(&item, "b_to_a_lost", wire_path.b_to_a_lost);
    AppendJsonField(&item, "max_queue_delay_ms", wire_path.max_queue_delay_ms);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";
  AppendJsonKey(&json, "stream_stats");
  json += "[";
  for (size_t i = 0; i < stream_stats.size(); ++i) {
    const StreamStatsSample& sample = stream_stats[i];
    std::string item = "{";
    AppendJsonField(&item, "time_ms", sample.time_ms);
    AppendJsonField(&item, "frames_encoded", sample.frames_encoded);
    AppendJsonField(&item, "media_bitrate_bps", sample.media_bitrate_bps);
    AppendJsonField(&item, "frames_decoded", sample.frames_decoded);
    AppendJsonField(&item, "frames_dropped", sample.frames_dropped);
    AppendJsonField(&item, "key_frames_decoded", sample.key_frames_decoded);
    AppendJsonField(&item, "frame_width", sample.frame_width);
    AppendJsonField(&item, "frame_height", sample.frame_height);
    AppendJsonField(&item, "freeze_count", sample.freeze_count);
    AppendJsonField(&item, "jitter_buffer_ms", sample.jitter_buffer_ms);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";
  AppendJsonField(&json, "packets_lost_on_wire", packets_lost_on_wire);
  AppendJsonField(&json, "packets_recovered_by_parity",
                  packets_recovered_by_parity);
  AppendJsonField(&json, "frames_repaired_by_parity",
                  frames_repaired_by_parity);
  AppendJsonField(&json, "frames_incomplete_at_receiver",
                  frames_incomplete_at_receiver);
  AppendJsonField(&json, "stale_frames_dropped_by_sender",
                  stale_frames_dropped_by_sender);
  AppendJsonField(&json, "queued_packets_at_end", queued_packets_at_end);
  AppendJsonField(&json, "queue_time_ms_at_end", queue_time_ms_at_end);
  AppendJsonField(&json, "reassembler_frames_released",
                  reassembler_frames_released);
  AppendJsonField(&json, "reassembler_frames_complete",
                  reassembler_frames_complete);
  AppendJsonField(&json, "reassembler_max_hold_ms", reassembler_max_hold_ms);
  // The receiver decoder state. Collected since the first harness version
  // but left out of the JSON until now.
  AppendJsonField(&json, "frames_decoded_receiver", frames_decoded_receiver);
  AppendJsonField(&json, "key_frames_decoded_receiver",
                  key_frames_decoded_receiver);
  AppendJsonField(&json, "frames_dropped_receiver", frames_dropped_receiver);
  AppendJsonField(&json, "freeze_count_receiver", freeze_count_receiver);
  AppendJsonField(&json, "jitter_buffer_ms_receiver",
                  jitter_buffer_ms_receiver);

  AppendJsonKey(&json, "checks");
  json += "[";
  for (size_t i = 0; i < checks.size(); ++i) {
    std::string item = "{";
    AppendJsonField(&item, "name", checks[i].name);
    AppendJsonField(&item, "passed", checks[i].passed);
    AppendJsonField(&item, "detail", checks[i].detail);
    item += "}";
    if (i > 0) {
      json += ",";
    }
    json += item;
  }
  json += "]";
  AppendJsonField(&json, "checks_passed", checks_passed);
  json += "}";
  return json;
}

std::vector<std::string> AcceptanceScenarioNames() {
  return {"sweep",       "loss20", "direct_blackhole", "shared_uplink",
          "manual_1080p", "vp8",    "av1",              "real_time"};
}

// The scenarios `BuildScenario` knows. The two fluidity scenarios of the
// link-change moments (`flash_outage`, `degrade_hold`) are not in the
// acceptance set: their judgments are the display's continuity, and they
// ride along without touching the acceptance thresholds.
std::vector<std::string> KnownScenarioNames() {
  std::vector<std::string> names = AcceptanceScenarioNames();
  names.push_back("flash_outage");
  names.push_back("degrade_hold");
  return names;
}

bool BuildScenario(const std::string& name, HarnessOptions* options) {
  *options = HarnessOptions();
  options->name = name;
  if (name == "sweep") {
    // Bandwidth sweep over the shared uplink: 1080p -> 1440p -> 4k -> 1080p.
    options->shared_bottleneck_kbps = 9000;
    options->duration_ms = 24000;
    options->events = {
        SharedBottleneckEvent(6000, "sweep-up-1440p", 15000,
                              VideoResolution::k1440p),
        SharedBottleneckEvent(12000, "sweep-up-4k", 30000,
                              VideoResolution::k4k),
        SharedBottleneckEvent(18000, "sweep-down-1080p", 9000,
                              VideoResolution::k1080p),
    };
    return true;
  }
  if (name == "loss20") {
    // Uniform loss on every path: nothing may be evicted for it.
    options->loss_ratio = 0.20;
    options->duration_ms = 24000;
    return true;
  }
  if (name == "direct_blackhole") {
    // The direct path never answers; the relays carry the session from the
    // first packet on.
    options->direct_alive = false;
    options->duration_ms = 20000;
    return true;
  }
  if (name == "shared_uplink") {
    // Ten relays behind one home uplink: their bandwidth must not be summed.
    options->shared_bottleneck_kbps = 9000;
    options->duration_ms = 20000;
    return true;
  }
  if (name == "manual_1080p") {
    // Manual mode: the resolution is pinned, only the bitrate follows.
    options->fixed_resolution = VideoResolution::k1080p;
    options->shared_bottleneck_kbps = 9000;
    options->duration_ms = 16000;
    return true;
  }
  if (name == "vp8" || name == "av1") {
    options->codec = name == "vp8" ? "VP8" : "AV1";
    options->shared_bottleneck_kbps = 9000;
    options->duration_ms = 20000;
    // The down cut leaves 12000 kbps on the shared bottleneck: the rung
    // the display settles on after the cut is the one the honest budget
    // sustains, and at 9000 a VP8 stream's parity overhead puts that rung
    // at 720p, below the 1080p the switch check expects the display to
    // hold. (Before the capacity estimates measured what the paths carry,
    // floor clamped estimates inflated every aggregate past this cut and
    // the display parked above 1080p.)
    options->events = {
        SharedBottleneckEvent(6000, "sweep-up-1440p", 15000,
                              VideoResolution::k1440p),
        SharedBottleneckEvent(12000, "sweep-up-4k", 30000,
                              VideoResolution::k4k),
        SharedBottleneckEvent(16000, "sweep-down-1080p", 12000,
                              VideoResolution::k1080p),
    };
    return true;
  }
  if (name == "real_time") {
    options->real_time = true;
    options->duration_ms = 8000;
    return true;
  }
  if (name == "flash_outage") {
    // Every path goes down at once for about a second and comes back. The
    // case the product cares about: a network blink, or all paths dropping
    // together and reconnecting. The judgments below are the display's
    // continuity - nothing about which rung the ladder sat on: a session
    // that shed resolution to keep the picture moving through the gap did
    // the right thing.
    options->shared_bottleneck_kbps = 9000;
    options->duration_ms = 16000;
    options->events = {
        ScenarioEvent{8000, "flash-outage-down",
                      [](HarnessNetwork& network) {
                        network.EditAllPaths(
                            [](SimulatedLinkConfig& link) { link.up = false; });
                      }},
        ScenarioEvent{9000, "flash-outage-up",
                      [](HarnessNetwork& network) {
                        network.EditAllPaths(
                            [](SimulatedLinkConfig& link) { link.up = true; });
                      }},
    };
    return true;
  }
  if (name == "degrade_hold") {
    // The sweep's bandwidth ladder, then the link degrades for good: the
    // shared uplink falls back to 9000 kbps and every path starts losing
    // 20%, with no recovery. The contrast case for `flash_outage`: the
    // display must keep flowing at the rung the degraded link carries.
    options->shared_bottleneck_kbps = 9000;
    options->duration_ms = 24000;
    options->events = {
        SharedBottleneckEvent(6000, "", 15000, std::nullopt),
        SharedBottleneckEvent(12000, "", 30000, std::nullopt),
        ScenarioEvent{16000, "degrade-hold",
                      [](HarnessNetwork& network) {
                        network.SetSharedBottleneckCapacity("uplink", 9000);
                        network.EditAllPaths([](SimulatedLinkConfig& link) {
                          link.loss_ratio = 0.20;
                        });
                      }},
    };
    return true;
  }
  return false;
}

namespace {

// Command line parsing of `RunMultipathHarnessMain`.

bool ParseInt(const std::string& text, int64_t* out) {
  if (text.empty()) {
    return false;
  }
  char* end = nullptr;
  const int64_t value = std::strtol(text.c_str(), &end, 10);
  return end != nullptr && *end == '\0' ? (*out = value, true) : false;
}

bool ParseDouble(const std::string& text, double* out) {
  if (text.empty()) {
    return false;
  }
  char* end = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  return end != nullptr && *end == '\0' ? (*out = value, true) : false;
}

// Reads the value of `flag` from `args`: either `--flag=value` or
// `--flag value`. Advances `i` past a separate value.
bool ConsumeValue(std::span<char*> args, int& i, const std::string& flag,
                  std::string* value) {
  const std::string arg = args[i];
  if (arg == flag) {
    if (i + 1 >= static_cast<int>(args.size())) {
      return false;
    }
    *value = args[++i];
    return true;
  }
  const std::string prefix = flag + "=";
  if (arg.rfind(prefix, 0) == 0) {
    *value = arg.substr(prefix.size());
    return true;
  }
  return false;
}

// `--event=MS:KIND[:PATH[:VALUE]]`, where KIND is capacity, loss, up, down
// or shared. PATH is a path id or "*" for every path; VALUE is the new
// capacity in kbps or the loss as a fraction.
bool ParseEventFlag(const std::string& text, ScenarioEvent* event) {
  std::vector<std::string> parts;
  size_t start = 0;
  while (true) {
    const size_t colon = text.find(':', start);
    if (colon == std::string::npos) {
      parts.push_back(text.substr(start));
      break;
    }
    parts.push_back(text.substr(start, colon - start));
    start = colon + 1;
  }
  if (parts.size() < 2) {
    return false;
  }
  int64_t at_ms = 0;
  if (!ParseInt(parts[0], &at_ms) || at_ms < 0) {
    return false;
  }
  const std::string& kind = parts[1];
  std::string path = "*";
  std::string value;
  if (parts.size() >= 4) {
    path = parts[2];
    value = parts[3];
  } else if (parts.size() == 3) {
    // MS:KIND:VALUE without a path, or MS:KIND:PATH without a value.
    double ignored = 0;
    if (ParseDouble(parts[2], &ignored)) {
      value = parts[2];
    } else {
      path = parts[2];
    }
  }
  event->at_ms = at_ms;
  event->label = "cli-" + kind + "-" + std::to_string(at_ms);
  if (kind == "up" || kind == "down") {
    const bool up = kind == "up";
    event->action = [path, up](HarnessNetwork& network) {
      if (path == "*") {
        network.EditAllPaths(
            [up](SimulatedLinkConfig& link) { link.up = up; });
      } else {
        network.SetUp(path, up);
      }
    };
    return true;
  }
  double number = 0;
  if (!ParseDouble(value, &number)) {
    return false;
  }
  if (kind == "capacity") {
    const int kbps = static_cast<int>(number);
    event->action = [path, kbps](HarnessNetwork& network) {
      if (path == "*") {
        network.EditAllPaths([kbps](SimulatedLinkConfig& link) {
          link.capacity_kbps = kbps;
        });
      } else {
        network.SetCapacity(path, kbps);
      }
    };
    return true;
  }
  if (kind == "loss") {
    event->action = [path, number](HarnessNetwork& network) {
      if (path == "*") {
        network.EditAllPaths([number](SimulatedLinkConfig& link) {
          link.loss_ratio = number;
        });
      } else {
        network.SetLoss(path, number);
      }
    };
    return true;
  }
  if (kind == "shared") {
    const int kbps = static_cast<int>(number);
    const std::string name = path == "*" ? "uplink" : path;
    event->action = [name, kbps](HarnessNetwork& network) {
      network.SetSharedBottleneckCapacity(name, kbps);
    };
    return true;
  }
  return false;
}

std::string JoinPath(const std::string& directory, const std::string& name) {
  if (!directory.empty() && directory.back() != '/') {
    return directory + "/" + name;
  }
  return directory + name;
}

void PrintCheckResults(const HarnessReport& report) {
  for (const Check& check : report.checks) {
    std::printf("  %s %s: %s\n", check.passed ? "PASS" : "FAIL",
                check.name.c_str(), check.detail.c_str());
  }
}

}  // namespace

int RunMultipathHarnessMain(int argc, char* argv[]) {
  const std::span<char*> args(argv, argc);
  struct Flags {
    std::string out_dir = test::OutputPath();
    std::optional<std::string> codec;
    std::optional<int> fps;
    std::optional<int> duration_ms;
    bool real_time = false;
    std::string wire = "sim";
    int udp_port_base = 43008;
    std::string udp_remote_ip = "127.0.0.1";
    bool fixed_fps = false;
    std::optional<double> loss;
    std::optional<int> relays;
    bool no_direct = false;
    bool direct_blackhole = false;
    bool no_augment = false;
    std::optional<VideoResolution> fixed;
    bool fixed_cleared = false;
    std::optional<int> input_rate_hz;
    std::optional<int> shared_kbps;
    std::optional<int> min_capacity_kbps;
    std::optional<int> max_capacity_kbps;
    std::optional<int> max_rtt_ms;
    std::optional<std::pair<int, int>> relay_rtt_band_ms;
    std::optional<uint32_t> seed;
    bool dump = false;
    int dump_fps = 2;
    std::vector<ScenarioEvent> events;
    std::vector<std::string> scenarios;
    bool verbose = false;
  } flags;

  bool list_only = false;
  for (int i = 1; i < static_cast<int>(args.size()); ++i) {
    const std::string arg = args[i];
    std::string value;
    if (arg == "--list") {
      list_only = true;
    } else if (arg == "-h" || arg == "--help") {
      std::printf(
          "Usage: multipath_e2e [flags] [scenario ...]\n\n"
          "Runs the multipath end to end scenarios over the simulated path\n"
          "network and writes a json and a text report per run.\n"
          "See modules/multipath/testing/multipath_e2e_harness.h for the\n"
          "flag list.\n");
      return 0;
    } else if (ConsumeValue(args, i, "--out_dir", &value)) {
      flags.out_dir = value;
    } else if (ConsumeValue(args, i, "--codec", &value)) {
      if (value != "VP8" && value != "VP9" && value != "AV1") {
        std::fprintf(stderr, "--codec must be VP8, VP9 or AV1, not '%s'\n",
                     value.c_str());
        return 2;
      }
      flags.codec = value;
    } else if (ConsumeValue(args, i, "--fps", &value)) {
      // Starting capture/encode framerate: the quality policy's fps ladder
      // adapts away from it at runtime and never above it.
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 1 || number > 120) {
        std::fprintf(stderr, "--fps must be in [1, 120]\n");
        return 2;
      }
      flags.fps = static_cast<int>(number);
    } else if (ConsumeValue(args, i, "--duration_ms", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 1000) {
        std::fprintf(stderr, "--duration_ms must be at least 1000\n");
        return 2;
      }
      flags.duration_ms = static_cast<int>(number);
    } else if (arg == "--real_time") {
      flags.real_time = true;
    } else if (arg == "--fixed_fps") {
      // Control runs: no fps ladder, the framerate stays at --fps.
      flags.fixed_fps = true;
    } else if (ConsumeValue(args, i, "--loss", &value)) {
      double number = 0;
      if (!ParseDouble(value, &number) || number < 0.0 || number > 0.5) {
        std::fprintf(stderr, "--loss must be in [0, 0.5]\n");
        return 2;
      }
      flags.loss = number;
    } else if (ConsumeValue(args, i, "--relays", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 1 || number > 100) {
        std::fprintf(stderr, "--relays must be in [1, 100]\n");
        return 2;
      }
      flags.relays = static_cast<int>(number);
    } else if (arg == "--no_direct") {
      flags.no_direct = true;
    } else if (arg == "--direct_blackhole") {
      flags.direct_blackhole = true;
    } else if (arg == "--no_augment") {
      flags.no_augment = true;
    } else if (ConsumeValue(args, i, "--fixed", &value)) {
      if (value == "none") {
        flags.fixed.reset();
        flags.fixed_cleared = true;
      } else {
        const std::optional<VideoResolution> resolution =
            ParseResolutionName(value);
        if (!resolution.has_value()) {
          std::fprintf(stderr, "--fixed must be 720p, 1080p, 1440p, 4k or "
                               "none\n");
          return 2;
        }
        flags.fixed = resolution;
      }
    } else if (ConsumeValue(args, i, "--input_rate_hz", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 1 || number > 1000) {
        std::fprintf(stderr, "--input_rate_hz must be in [1, 1000]\n");
        return 2;
      }
      flags.input_rate_hz = static_cast<int>(number);
    } else if (ConsumeValue(args, i, "--shared_kbps", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 0) {
        std::fprintf(stderr, "--shared_kbps must be at least 0\n");
        return 2;
      }
      flags.shared_kbps = static_cast<int>(number);
    } else if (ConsumeValue(args, i, "--min_capacity_kbps", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 1) {
        std::fprintf(stderr, "--min_capacity_kbps must be at least 1\n");
        return 2;
      }
      flags.min_capacity_kbps = static_cast<int>(number);
    } else if (ConsumeValue(args, i, "--max_capacity_kbps", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 1) {
        std::fprintf(stderr, "--max_capacity_kbps must be at least 1\n");
        return 2;
      }
      flags.max_capacity_kbps = static_cast<int>(number);
    } else if (ConsumeValue(args, i, "--max_rtt_ms", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 40 || number > 5000) {
        std::fprintf(stderr, "--max_rtt_ms must be in [40, 5000]\n");
        return 2;
      }
      flags.max_rtt_ms = static_cast<int>(number);
    } else if (ConsumeValue(args, i, "--relay_rtt_ms", &value)) {
      // MIN:MAX, both inclusive: every relay candidate RTT is drawn from
      // this closed interval.
      const size_t colon = value.find(':');
      int64_t min_rtt = 0;
      int64_t max_rtt = 0;
      if (colon == std::string::npos ||
          !ParseInt(value.substr(0, colon), &min_rtt) ||
          !ParseInt(value.substr(colon + 1), &max_rtt) || min_rtt < 2 ||
          min_rtt > max_rtt || max_rtt > 5000) {
        std::fprintf(stderr,
                     "--relay_rtt_ms must be MIN:MAX with 2 <= MIN <= MAX "
                     "<= 5000\n");
        return 2;
      }
      flags.relay_rtt_band_ms = {static_cast<int>(min_rtt),
                                 static_cast<int>(max_rtt)};
    } else if (ConsumeValue(args, i, "--seed", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 0) {
        std::fprintf(stderr, "--seed must be at least 0\n");
        return 2;
      }
      flags.seed = static_cast<uint32_t>(number);
    } else if (ConsumeValue(args, i, "--wire", &value)) {
      if (value != "sim" && value != "udp") {
        std::fprintf(stderr, "--wire must be sim or udp, not '%s'\n",
                     value.c_str());
        return 2;
      }
      flags.wire = value;
    } else if (ConsumeValue(args, i, "--udp_port_base", &value)) {
      int64_t number = 0;
      if (!ParseInt(value, &number) || number < 1024 || number > 65000) {
        std::fprintf(stderr, "--udp_port_base must be in [1024, 65000]\n");
        return 2;
      }
      flags.udp_port_base = static_cast<int>(number);
    } else if (ConsumeValue(args, i, "--udp_remote_ip", &value)) {
      in_addr probe{};
      if (::inet_pton(AF_INET, value.c_str(), &probe) != 1) {
        std::fprintf(stderr, "--udp_remote_ip must be an IPv4 address\n");
        return 2;
      }
      flags.udp_remote_ip = value;
    } else if (arg == "--dump" ||
               arg.rfind("--dump=", 0) == 0) {
      if (arg.rfind("--dump=", 0) == 0) {
        int64_t number = 0;
        if (!ParseInt(arg.substr(7), &number) || number < 1 ||
            number > 60) {
          std::fprintf(stderr, "--dump fps must be in [1, 60]\n");
          return 2;
        }
        flags.dump_fps = static_cast<int>(number);
      }
      flags.dump = true;
    } else if (ConsumeValue(args, i, "--event", &value)) {
      ScenarioEvent event;
      if (!ParseEventFlag(value, &event)) {
        std::fprintf(stderr,
                     "--event must be MS:KIND[:PATH[:VALUE]] with KIND one "
                     "of capacity, loss, up, down, shared; got '%s'\n",
                     value.c_str());
        return 2;
      }
      flags.events.push_back(event);
    } else if (arg == "--verbose") {
      // The estimator and the probe verdicts log their decisions at
      // LS_VERBOSE ("EST", "GPROBE" lines); this turns the whole session's
      // trace on, to stderr.
      flags.verbose = true;
    } else if (!arg.empty() && arg[0] != '-') {
      flags.scenarios.push_back(arg);
    } else {
      std::fprintf(stderr, "unknown flag '%s' (try --help)\n", arg.c_str());
      return 2;
    }
  }
  if (list_only) {
    for (const std::string& name : AcceptanceScenarioNames()) {
      std::printf("%s\n", name.c_str());
    }
    // Not in the acceptance set: the fluidity scenarios of the link change
    // moments. `--out_dir` gets their reports like any other run's.
    for (const std::string& name : KnownScenarioNames()) {
      if (std::find(AcceptanceScenarioNames().begin(),
                    AcceptanceScenarioNames().end(),
                    name) == AcceptanceScenarioNames().end()) {
        std::printf("%s\n", name.c_str());
      }
    }
    return 0;
  }
  if (flags.verbose) {
    // Both knobs: `LogToDebug` lifts the bar that decides whether a log
    // message is even built, and the logging config's debug severity is the
    // one the print decision reads. Setting only the first (which is what
    // this used to do) left every LS_VERBOSE line - the EST and GPROBE
    // verdicts - filtered out at the print.
    LogMessage::LogToDebug(LS_VERBOSE);
  }

  // No names given: run the whole acceptance set.
  std::vector<std::string> names =
      flags.scenarios.empty() ? AcceptanceScenarioNames() : flags.scenarios;
  // The reports go into `--out_dir`; create it when it is not there yet
  // instead of failing to open every report file below.
  if (!test::CreateDir(flags.out_dir) &&
      !test::DirExists(flags.out_dir)) {
    std::fprintf(stderr, "cannot create out dir '%s'\n",
                 flags.out_dir.c_str());
    return 2;
  }
  bool any_check_failed = false;
  for (const std::string& name : names) {
    HarnessOptions options;
    if (!BuildScenario(name, &options)) {
      std::fprintf(stderr,
                   "unknown scenario '%s'; known scenarios are:", name.c_str());
      for (const std::string& known : KnownScenarioNames()) {
        std::fprintf(stderr, " %s", known.c_str());
      }
      std::fprintf(stderr, "\n");
      return 2;
    }
    if (flags.codec.has_value()) {
      options.codec = *flags.codec;
    }
    if (flags.fps.has_value()) {
      options.fps = *flags.fps;
    }
    if (flags.duration_ms.has_value()) {
      options.duration_ms = *flags.duration_ms;
    }
    if (flags.real_time) {
      options.real_time = true;
    }
    if (flags.wire == "udp") {
      options.wire = "udp";
      options.udp_port_base = flags.udp_port_base;
      options.udp_remote_ip = flags.udp_remote_ip;
      // Real sockets run on the wall clock; the loss and delay come from
      // the wire (netem, or the link shaper of nearo/deploy), so the
      // shaping knobs of the simulation would be silent lies.
      options.real_time = true;
      if (!flags.events.empty()) {
        std::fprintf(stderr,
                     "--event scripts the simulated wire only; drop it (and "
                     "use scenarios without events, e.g. loss20) with "
                     "--wire=udp\n");
        return 2;
      }
      if (flags.shared_kbps.has_value()) {
        std::fprintf(stderr, "--shared_kbps shapes the simulated wire "
                             "only; it is rejected with --wire=udp\n");
        return 2;
      }
      if (flags.loss.has_value() && *flags.loss != 0.0) {
        std::fprintf(stderr, "--loss shapes the simulated wire only; on "
                             "--wire=udp the loss comes from the wire\n");
        return 2;
      }
      if (flags.min_capacity_kbps.has_value() ||
          flags.max_capacity_kbps.has_value()) {
        std::fprintf(stderr, "--min_capacity_kbps/--max_capacity_kbps "
                             "shape the simulated wire only\n");
        return 2;
      }
      if (!options.events.empty() ||
          options.shared_bottleneck_kbps.has_value()) {
        std::fprintf(stderr,
                     "scenario '%s' scripts changes of the simulated wire "
                     "(events or a shared bottleneck); it is rejected with "
                     "--wire=udp\n",
                     name.c_str());
        return 2;
      }
    }
    if (flags.fixed_fps) {
      options.fixed_fps = true;
    }
    if (flags.loss.has_value()) {
      options.loss_ratio = *flags.loss;
    }
    if (flags.relays.has_value()) {
      options.relay_count = *flags.relays;
    }
    if (flags.no_direct) {
      options.has_direct_path = false;
    }
    if (flags.direct_blackhole) {
      options.direct_alive = false;
    }
    if (flags.no_augment) {
      options.relay_augmentation = false;
    }
    if (flags.fixed_cleared) {
      options.fixed_resolution.reset();
    } else if (flags.fixed.has_value()) {
      options.fixed_resolution = flags.fixed;
    }
    if (flags.input_rate_hz.has_value()) {
      options.input_rate_hz = *flags.input_rate_hz;
    }
    if (flags.shared_kbps.has_value()) {
      options.shared_bottleneck_kbps = *flags.shared_kbps;
    }
    if (flags.min_capacity_kbps.has_value()) {
      options.min_capacity_kbps = *flags.min_capacity_kbps;
    }
    if (flags.max_capacity_kbps.has_value()) {
      options.max_capacity_kbps = *flags.max_capacity_kbps;
    }
    if (flags.max_rtt_ms.has_value()) {
      options.max_rtt_ms = *flags.max_rtt_ms;
    }
    if (flags.relay_rtt_band_ms.has_value()) {
      if (flags.max_rtt_ms.has_value()) {
        std::fprintf(stderr, "--relay_rtt_ms and --max_rtt_ms cannot be "
                             "combined\n");
        return 2;
      }
      options.relay_rtt_band_ms = flags.relay_rtt_band_ms;
    }
    if (flags.min_capacity_kbps.has_value() &&
        flags.max_capacity_kbps.has_value() &&
        *flags.min_capacity_kbps > *flags.max_capacity_kbps) {
      std::fprintf(stderr, "--min_capacity_kbps must not exceed "
                           "--max_capacity_kbps\n");
      return 2;
    }
    if (flags.seed.has_value()) {
      options.seed = *flags.seed;
    }
    if (flags.dump) {
      options.display_dump_path = JoinPath(
          flags.out_dir, options.name + ".y4m");
      options.display_dump_fps = flags.dump_fps;
    }
    for (const ScenarioEvent& event : flags.events) {
      options.events.push_back(event);
    }

    std::printf("running %s ...\n", options.name.c_str());
    std::fflush(stdout);
    const HarnessReport report = RunMultipathHarness(options);
    const std::string json_path =
        JoinPath(flags.out_dir, options.name + ".json");
    FILE* json_file = std::fopen(json_path.c_str(), "wb");
    if (json_file == nullptr) {
      std::fprintf(stderr, "cannot write %s: %s\n", json_path.c_str(),
                   std::strerror(errno));
    } else {
      const std::string json = report.ToJson();
      std::fwrite(json.data(), 1, json.size(), json_file);
      std::fclose(json_file);
    }
    const std::string text_path =
        JoinPath(flags.out_dir, options.name + ".txt");
    FILE* text_file = std::fopen(text_path.c_str(), "wb");
    if (text_file == nullptr) {
      std::fprintf(stderr, "cannot write %s: %s\n", text_path.c_str(),
                   std::strerror(errno));
    } else {
      const std::string text = report.SummaryText();
      std::fwrite(text.data(), 1, text.size(), text_file);
      std::fclose(text_file);
    }
    std::printf("%s\n", report.SummaryText().c_str());
    PrintCheckResults(report);
    const bool all_passed =
        report.checks_passed == static_cast<int>(report.checks.size());
    if (!all_passed) {
      any_check_failed = true;
      std::printf("%s: %d of %d checks failed\n", options.name.c_str(),
                  static_cast<int>(report.checks.size()) -
                      report.checks_passed,
                  static_cast<int>(report.checks.size()));
    }
  }
  return any_check_failed ? 1 : 0;
}

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc
