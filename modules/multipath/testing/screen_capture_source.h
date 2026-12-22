/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_TESTING_SCREEN_CAPTURE_SOURCE_H_
#define MODULES_MULTIPATH_TESTING_SCREEN_CAPTURE_SOURCE_H_

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "api/scoped_refptr.h"
#include "api/task_queue/task_queue_base.h"
#include "api/units/timestamp.h"
#include "api/video/video_frame.h"
#include "api/video/video_source_interface.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/task_utils/repeating_task.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {
class I420Buffer;

namespace multipath {
namespace testing {

// Stands in for the screen capture of the controlled side.
//
// The source renders a 4K desktop every frame: a scrolling document window,
// a picture window that changes now and then, a status line with the frame
// counter and a moving cursor. Frames are scaled to the resolution the
// quality policy asks for before they reach the encoder, which is what a
// capture pipeline does when it switches resolution.
class ScreenCaptureSource : public VideoSourceInterface<VideoFrame> {
 public:
  struct Options {
    int fps = 30;
    int native_width = 3840;
    int native_height = 2160;
    // I420 still (width x height x 1.5 bytes) for the picture window. When
    // it cannot be read a procedural picture is used.
    std::string photo_path;
    int photo_width = 1850;
    int photo_height = 1110;
  };

  ScreenCaptureSource(Clock* clock,
                      TaskQueueBase* queue,
                      Options options);
  ~ScreenCaptureSource() override;

  // All methods below run on `queue` unless noted.
  void Start();
  void Stop();
  // Resolution the frames are delivered at, from the next frame on.
  // Dimensions are rounded down to even numbers, which I420 needs.
  void SetOutputResolution(int width, int height);
  int output_width() const { return out_width_; }
  int output_height() const { return out_height_; }

  // Capture cadence from the next tick of the capture task on. This is how
  // the harness applies the quality policy's fps ladder: the source simply
  // produces fewer or more frames per second.
  void SetFps(int fps);

  // VideoSourceInterface
  void AddOrUpdateSink(VideoSinkInterface<VideoFrame>* sink,
                       const VideoSinkWants& wants) override;
  void RemoveSink(VideoSinkInterface<VideoFrame>* sink) override;

  // Any thread.
  std::optional<Timestamp> CaptureTimeOf(uint32_t rtp_timestamp) const;
  // Learns the constant offset between the RTP timestamps the receiver
  // reports (`wire_stamps`) and this source's own 90 kHz capture stamps,
  // and stores it for `CaptureTimeOf`. The send pipeline adds a random
  // start offset to the stream's RTP timestamps (RTPSender picks one per
  // session), so the two stamp families are otherwise incomparable. The
  // offset is found by trying each captured stamp as the anchor of the
  // first wire stamp and keeping the only offset that lands every wire
  // stamp exactly on a captured one; it gives up (returns false) while
  // the stamps seen so far do not pin it down, so the caller can retry
  // with more stamps. True once the offset is learned.
  bool AlignWireTimestamps(std::span<const uint32_t> wire_stamps);
  uint64_t frames_captured() const;

 private:
  void CaptureFrame();
  void RenderDesktop(int64_t frame_index, int64_t time_ms);

  const Options options_;
  Clock* const clock_;
  TaskQueueBase* const queue_;
  VideoSinkInterface<VideoFrame>* sink_ = nullptr;
  bool running_ = false;
  RepeatingTaskHandle task_;
  int out_width_ = 1920;
  int out_height_ = 1080;
  // Capture cadence, read by the capture task on `queue_` and written by
  // `SetFps` on `queue_`.
  int capture_fps_ = 30;

  scoped_refptr<I420Buffer> desktop_;
  // Static parts of the screen.
  scoped_refptr<I420Buffer> wallpaper_;
  scoped_refptr<I420Buffer> document_;
  scoped_refptr<I420Buffer> picture_;
  int document_scroll_ = 0;

  mutable Mutex lock_;
  uint64_t frames_captured_ RTC_GUARDED_BY(&lock_) = 0;
  std::map<uint32_t, Timestamp> capture_times_ RTC_GUARDED_BY(&lock_);
  std::deque<uint32_t> capture_order_ RTC_GUARDED_BY(&lock_);
  // The nearest captured stamp to `local` within the tolerance, or
  // nullopt; called with `lock_` held.
  std::optional<std::pair<uint32_t, Timestamp>> NearestCaptureStamp(
      uint32_t local) const RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);
  // The wire-to-capture stamp offset once `AlignWireTimestamps` found it.
  std::optional<uint32_t> wire_offset_ RTC_GUARDED_BY(&lock_);
};

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_TESTING_SCREEN_CAPTURE_SOURCE_H_
