/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_TESTING_MULTIPATH_E2E_HARNESS_INTERNAL_H_
#define MODULES_MULTIPATH_TESTING_MULTIPATH_E2E_HARNESS_INTERNAL_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "api/environment/environment.h"
#include "api/field_trials.h"
#include "api/rtp_headers.h"
#include "api/scoped_refptr.h"
#include "api/task_queue/pending_task_safety_flag.h"
#include "api/task_queue/task_queue_base.h"
#include "api/test/time_controller.h"
#include "api/units/timestamp.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"
#include "call/video_receive_stream.h"
#include "call/video_send_stream.h"
#include "modules/multipath/path_session.h"
#include "modules/multipath/testing/multipath_e2e_harness.h"
#include "modules/multipath/testing/simulated_path_network.h"
#include "modules/multipath/testing/udp_path_network.h"
#include "modules/rtp_rtcp/include/rtp_header_extension_map.h"
#include "rtc_base/buffer.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/task_utils/repeating_task.h"

namespace webrtc {
class Call;
class Clock;
class I420Buffer;
class VideoBitrateAllocatorFactory;
class VideoDecoderFactory;
class VideoEncoderFactory;
struct PacketInfo;
}  // namespace webrtc

namespace webrtc {
namespace multipath {
namespace testing {

class ScreenCaptureSource;

constexpr int64_t kTimelineIntervalMs = 100;
constexpr int64_t kPathIntervalMs = 1000;
constexpr int64_t kStreamStatsIntervalMs = 250;
// The ladder has about this long to show a scripted change on the display.
// The budget covers the honest measurement of the change (a control pass,
// the ~200 ms input filter), the policy's up dwell, one rung of the fall
// on the way down, and one encoder restart on a keyframe. It was 1000 ms
// while the estimator reported floor clamped budgets - which made every
// rung affordable and the ladder move on the filter alone. With estimates
// that reflect what the paths carry, a rung move waits for a measurement
// pass, which puts the honest latency at 0.9-1.3 s (measured, seed 7,
// VP9/VP8/AV1).
constexpr int64_t kSwitchBudgetMs = 1500;
constexpr char kDirectPathId[] = "direct";

std::string RelayId(int index);
std::string ResolutionOf(int width, int height);
std::string PhaseName(PathPhase phase);

// Bytes per 100 ms bucket of one traffic class on the wire.
class TrafficBuckets {
 public:
  void Add(int64_t time_ms, size_t bytes);
  int KbpsOverSecond(int64_t now_ms) const;
  int PeakKbps100ms(int64_t now_ms) const;

 private:
  std::deque<std::pair<int64_t, size_t>> buckets_;
};

// Encoder and decoder counters, four times a second.
struct StreamStatsSample {
  int64_t time_ms = 0;
  uint32_t frames_encoded = 0;
  uint64_t total_encode_time_ms = 0;
  int media_bitrate_bps = 0;
  uint32_t frames_decoded = 0;
  uint32_t frames_dropped = 0;
  uint32_t key_frames_decoded = 0;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  uint32_t freeze_count = 0;
  int32_t jitter_buffer_ms = 0;
};

// The controller's display: records every frame it is handed and can write
// a small Y4M of them.
class DisplaySink : public VideoSinkInterface<VideoFrame> {
 public:
  DisplaySink(Clock* clock, ScreenCaptureSource* source);
  ~DisplaySink() override;

  void EnableDump(const std::string& path, int fps);

  // VideoSinkInterface
  void OnFrame(const VideoFrame& frame) override;

  // Hands the recorded frames to the caller.
  std::vector<DisplayedFrame> TakeFrames();
  size_t FramesSince(int64_t time_ms) const;
  size_t frame_count() const;
  DisplayedFrame LastFrame() const;

 private:
  void Dump(const VideoFrame& frame);
  // Fills in `frame.capture_to_display_ms` from the capture source.
  void FillLatency(DisplayedFrame* frame, Timestamp displayed_at) const;

  Clock* const clock_;
  ScreenCaptureSource* const source_;
  mutable Mutex lock_;
  std::vector<DisplayedFrame> frames_ RTC_GUARDED_BY(&lock_);
  // The wire RTP timestamps of the frames above, for the capture source's
  // wire-to-capture stamp alignment.
  std::vector<uint32_t> wire_stamps_ RTC_GUARDED_BY(&lock_);
  FILE* file_ = nullptr;
  int64_t dump_interval_ms_ = 500;
  int64_t last_dump_ms_ = -1;
  scoped_refptr<I420Buffer> dump_buffer_;
};

// Counts the control input that arrives at the controlled side.
class InputReceiver : public ControlInputReceiver {
 public:
  void OnControlInput(std::span<const uint8_t> body,
                      Timestamp send_time,
                      Timestamp arrival) override {
    received_.fetch_add(1, std::memory_order_relaxed);
  }
  uint64_t received() const { return received_.load(std::memory_order_relaxed); }

 private:
  std::atomic<uint64_t> received_{0};
};

// RTCP from the receiver Call reaches the receiving session one task hop
// later instead of inline. The receiver flushes its buffered NACKs while it
// is still inside the RTP packet that triggered them, and that packet
// arrives from the session's reassembler in the middle of releasing a frame
// (`PathReassembler::ReleaseRange` -> `MultipathSession::DeliverRtp`).
// `MultipathSession::SendRtcp` pumps the session, which re-runs the
// reassembler while it is still walking its pending set: the nested release
// erases packets that the outer release loop erases again, and the release
// loop crashes on the freed node. One task hop at the same simulated time
// keeps the wire order and breaks that cycle.
class DeferredRtcpTransport : public Transport {
 public:
  DeferredRtcpTransport(TaskQueueBase* queue, MultipathSession* session)
      : queue_(queue), session_(session) {}

  DeferredRtcpTransport(const DeferredRtcpTransport&) = delete;
  DeferredRtcpTransport& operator=(const DeferredRtcpTransport&) = delete;

  // A receiving Call never sends RTP; forward, should that ever change.
  bool SendRtp(std::span<const uint8_t> packet,
               const PacketOptions& options) override {
    return session_->SendRtp(packet, options);
  }

  bool SendRtcp(std::span<const uint8_t> packet,
                const PacketOptions& options) override {
    if (stopped_) {
      return true;
    }
    queue_->PostTask(SafeTask(
        alive_.flag(),
        [this, packet = Buffer(packet.data(), packet.size()), options] {
          session_->SendRtcp(packet, options);
        }));
    return true;
  }

  // Drops still queued RTCP before the session goes away; called from
  // `TeardownOnQueue` while everything is still on `queue_`.
  void Stop() {
    stopped_ = true;
    alive_.reset();
  }

 private:
  TaskQueueBase* queue_;
  MultipathSession* session_;
  ScopedTaskSafety alive_;
  bool stopped_ = false;
};

// Builds and runs one scenario.
class Harness {
 public:
  explicit Harness(const HarnessOptions& options);
  ~Harness();

  HarnessReport Run();

 private:
  // All methods below other than `Run`, `Tick` and `Finalize` run on
  // `queue_`.
  void BuildOnQueue();
  void ConnectOnQueue();
  void ScheduleEvents();
  void SendInput();
  void FetchStreamStats();
  void CollectOnQueue();
  void TeardownOnQueue();
  // Main thread.
  void Tick(Timestamp now);
  void ApplyQualityTarget(const SessionStats& stats);
  void RecordTimeline(Timestamp now, const SessionStats& stats);
  void RecordPaths(Timestamp now, const SessionStats& stats);
  // Queue.
  void OnWireEvent(const WireEvent& event);
  // Main thread, after the session ended.
  HarnessReport Finalize();
  void AddCheck(const std::string& name,
                bool passed,
                const std::string& detail);

  // The encoder config of one (re)configuration: everything the send stream
  // was built with, at `max_framerate`. A fps step of the quality policy
  // goes out as a reconfigure with a new cap.
  VideoEncoderConfig MakeEncoderConfig(int max_framerate) const;

  const HarnessOptions options_;
  std::unique_ptr<TimeController> time_controller_;
  FieldTrials field_trials_;
  Environment env_;
  std::unique_ptr<TaskQueueBase, TaskQueueDeleter> queue_;
  std::unique_ptr<VideoEncoderFactory> encoder_factory_;
  std::unique_ptr<VideoDecoderFactory> decoder_factory_;
  std::unique_ptr<VideoBitrateAllocatorFactory> allocator_factory_;
  RtpHeaderExtensionMap rtp_extensions_;

  // Everything from here on is created and destroyed on `queue_`.
  ScopedTaskSafety safety_;
  std::unique_ptr<HarnessNetwork> network_;
  std::unique_ptr<MultipathSession> controlled_;
  std::unique_ptr<MultipathSession> controller_;
  // Sits between the receive stream and `controller_`, see the class
  // comment. Declared before the stream pointers so it outlives them.
  std::unique_ptr<DeferredRtcpTransport> recv_rtcp_transport_;
  std::unique_ptr<Call> call_controlled_;
  std::unique_ptr<Call> call_controller_;
  VideoSendStream* send_stream_ = nullptr;
  VideoReceiveStreamInterface* recv_stream_ = nullptr;
  std::unique_ptr<ScreenCaptureSource> source_;
  std::unique_ptr<DisplaySink> display_;
  std::unique_ptr<InputReceiver> input_receiver_;
  RepeatingTaskHandle input_task_;
  RepeatingTaskHandle stream_stats_task_;
  int applied_width_ = 0;
  int applied_height_ = 0;
  int applied_fps_ = 0;
  int64_t connect_at_ms_ = -1;
  int64_t last_timeline_ms_ = -1;
  int64_t last_paths_ms_ = -1;
  // Path id -> (time, bytes sent) at the previous path sample.
  std::map<std::string, std::pair<int64_t, uint64_t>> last_wire_bytes_;
  std::vector<ScenarioEvent> expectations_;
  std::vector<NetworkChange> network_changes_;

  // Shared between the queue and the main thread.
  mutable Mutex mutex_;
  TrafficBuckets send_total_ RTC_GUARDED_BY(&mutex_);
  TrafficBuckets send_media_ RTC_GUARDED_BY(&mutex_);
  TrafficBuckets send_parity_ RTC_GUARDED_BY(&mutex_);
  TrafficBuckets send_rtx_ RTC_GUARDED_BY(&mutex_);
  TrafficBuckets send_probe_ RTC_GUARDED_BY(&mutex_);
  uint64_t video_packets_lost_ RTC_GUARDED_BY(&mutex_) = 0;
  std::string first_media_path_ RTC_GUARDED_BY(&mutex_);
  std::vector<StreamStatsSample> stream_stats_ RTC_GUARDED_BY(&mutex_);
  int encoder_bitrate_bps_ RTC_GUARDED_BY(&mutex_) = 0;
  int64_t input_received_ RTC_GUARDED_BY(&mutex_) = 0;
  std::vector<int64_t> input_latencies_ RTC_GUARDED_BY(&mutex_);
  std::vector<DisplayedFrame> frames_pending_ RTC_GUARDED_BY(&mutex_);
  SessionStats final_controlled_ RTC_GUARDED_BY(&mutex_);
  SessionStats final_controller_ RTC_GUARDED_BY(&mutex_);
  std::vector<SimulatedPathMetrics> final_wire_ RTC_GUARDED_BY(&mutex_);

  HarnessReport report_;
};

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_TESTING_MULTIPATH_E2E_HARNESS_INTERNAL_H_
