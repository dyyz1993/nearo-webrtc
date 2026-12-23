/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#pragma allow_unsafe_buffers  // Test renderer: plane addressing goes to libyuv.

#include "modules/multipath/testing/screen_capture_source.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "api/video/i420_buffer.h"
#include "api/video/video_frame_buffer.h"
#include "rtc_base/checks.h"
#include "third_party/libyuv/include/libyuv.h"

namespace webrtc {
namespace multipath {
namespace testing {
namespace {

constexpr int kDocumentWidth = 1800;
constexpr int kDocumentHeight = 9000;
constexpr int kWindowX = 160;
constexpr int kWindowY = 120;
constexpr int kWindowWidth = 1840;
constexpr int kWindowHeight = 1020;
constexpr int kPictureX = 2200;
constexpr int kPictureY = 200;
constexpr int kPictureWidth = 1440;
constexpr int kPictureHeight = 880;

// 5x7 bitmap font, one byte per row, bit 0 is the leftmost column.
// Order: 0-9, A-Z, space : . - % / ( ) = , _
const uint8_t kFont[47][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}, {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    {0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13}, {0x01, 0x02, 0x04, 0x04, 0x08, 0x10, 0x10},
    {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}, {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    {0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
};

int GlyphIndex(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'A' && c <= 'Z') {
    return 10 + c - 'A';
  }
  if (c >= 'a' && c <= 'z') {
    return 10 + c - 'a';
  }
  switch (c) {
    case ' ':
      return 36;
    case ':':
      return 37;
    case '.':
      return 38;
    case '-':
      return 39;
    case '%':
      return 40;
    case '/':
      return 41;
    case '(':
      return 42;
    case ')':
      return 43;
    case '=':
      return 44;
    case ',':
      return 45;
    case '_':
      return 46;
    default:
      return 36;
  }
}

// Fills a rectangle with one YUV color.
void FillRect(const scoped_refptr<I420Buffer>& buffer,
              int x,
              int y,
              int width,
              int height,
              uint8_t luma,
              uint8_t chroma_u = 128,
              uint8_t chroma_v = 128) {
  libyuv::I420Rect(buffer->MutableDataY(), buffer->StrideY(),
                   buffer->MutableDataU(), buffer->StrideU(),
                   buffer->MutableDataV(), buffer->StrideV(), x, y, width,
                   height, luma, chroma_u, chroma_v);
}

// Draws text into the luma plane on top of a background rectangle.
void DrawText(const scoped_refptr<I420Buffer>& buffer,
              const std::string& text,
              int x,
              int y,
              int scale,
              uint8_t luma,
              uint8_t background) {
  const int pad = scale;
  const int text_width = (static_cast<int>(text.size()) * 6 - 1) * scale;
  const int text_height = 7 * scale;
  FillRect(buffer, x - pad, y - pad, text_width + 2 * pad,
           text_height + 2 * pad, background);
  uint8_t* plane = buffer->MutableDataY();
  const int stride = buffer->StrideY();
  for (size_t i = 0; i < text.size(); ++i) {
    const uint8_t* glyph = kFont[GlyphIndex(text[i])];
    for (int row = 0; row < 7; ++row) {
      for (int column = 0; column < 5; ++column) {
        if ((glyph[row] & (1 << column)) == 0) {
          continue;
        }
        for (int dy = 0; dy < scale; ++dy) {
          uint8_t* line = plane + (y + row * scale + dy) * stride +
                          x + (static_cast<int>(i) * 6 + column) * scale;
          std::memset(line, luma, scale);
        }
      }
    }
  }
}

// Copies a sub rectangle between I420 images.
void Blit(const scoped_refptr<I420Buffer>& source,
          int source_x,
          int source_y,
          int width,
          int height,
          const scoped_refptr<I420Buffer>& target,
          int target_x,
          int target_y) {
  libyuv::CopyPlane(
      source->DataY() + source_x + source_y * source->StrideY(),
      source->StrideY(),
      target->MutableDataY() + target_x + target_y * target->StrideY(),
      target->StrideY(), width, height);
  const int half_width = (width + 1) / 2;
  const int half_height = (height + 1) / 2;
  libyuv::CopyPlane(
      source->DataU() + source_x / 2 + source_y / 2 * source->StrideU(),
      source->StrideU(),
      target->MutableDataU() + target_x / 2 + target_y / 2 * target->StrideU(),
      target->StrideU(), half_width, half_height);
  libyuv::CopyPlane(
      source->DataV() + source_x / 2 + source_y / 2 * source->StrideV(),
      source->StrideV(),
      target->MutableDataV() + target_x / 2 + target_y / 2 * target->StrideV(),
      target->StrideV(), half_width, half_height);
}

std::string Number(uint64_t value, int width) {
  std::string digits = std::to_string(value);
  return std::string(width > static_cast<int>(digits.size())
                         ? width - digits.size()
                         : 0,
                     '0') +
         digits;
}

scoped_refptr<I420Buffer> LoadI420(const std::string& path,
                                   int width,
                                   int height) {
  if (path.empty()) {
    return nullptr;
  }
  FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return nullptr;
  }
  scoped_refptr<I420Buffer> image = I420Buffer::Create(width, height);
  const size_t luma = static_cast<size_t>(width) * height;
  const size_t read =
      std::fread(image->MutableDataY(), 1, luma, file) +
      std::fread(image->MutableDataU(), 1, luma / 4, file) +
      std::fread(image->MutableDataV(), 1, luma / 4, file);
  std::fclose(file);
  return read == luma + luma / 2 ? image : nullptr;
}

scoped_refptr<I420Buffer> MakeProceduralPicture(int variant) {
  scoped_refptr<I420Buffer> picture =
      I420Buffer::Create(kPictureWidth, kPictureHeight);
  for (int band = 0; band < 16; ++band) {
    const int y0 = band * kPictureHeight / 16;
    const int y1 = (band + 1) * kPictureHeight / 16;
    const int phase = (band + variant * 5) % 8;
    FillRect(picture, 0, y0, kPictureWidth, y1 - y0, 60 + phase * 20,
             90 + phase * 9, 160 - phase * 7);
  }
  for (int block = 0; block < 12; ++block) {
    const int x = (block * 397 + variant * 611) % (kPictureWidth - 200);
    const int y = (block * 233 + variant * 97) % (kPictureHeight - 120);
    FillRect(picture, x, y, 180, 100, 200 + (block % 3) * 20, 128, 128);
    DrawText(picture, "ITEM " + Number(block, 2), x + 8, y + 10, 4, 16, 235);
  }
  return picture;
}

}  // namespace

ScreenCaptureSource::ScreenCaptureSource(Clock* clock,
                                         TaskQueueBase* queue,
                                         Options options)
    : options_(options),
      clock_(clock),
      queue_(queue),
      capture_fps_(std::max(1, options_.fps)) {
  out_width_ = std::max(2, options_.native_width & ~1);
  out_height_ = std::max(2, options_.native_height & ~1);
}

ScreenCaptureSource::~ScreenCaptureSource() {
  RTC_DCHECK(queue_->IsCurrent());
  task_.Stop();
}

void ScreenCaptureSource::SetOutputResolution(int width, int height) {
  RTC_DCHECK(queue_->IsCurrent());
  // I420 chroma subsampling needs even dimensions; the switch takes effect
  // on the next captured frame.
  out_width_ = std::max(2, width & ~1);
  out_height_ = std::max(2, height & ~1);
}

void ScreenCaptureSource::SetFps(int fps) {
  RTC_DCHECK(queue_->IsCurrent());
  // The capture task reads this every tick, so the new cadence takes effect
  // on the next frame.
  capture_fps_ = std::max(1, fps);
}

void ScreenCaptureSource::AddOrUpdateSink(VideoSinkInterface<VideoFrame>* sink,
                                          const VideoSinkWants& wants) {
  RTC_DCHECK(queue_->IsCurrent());
  sink_ = sink;
}

void ScreenCaptureSource::RemoveSink(VideoSinkInterface<VideoFrame>* sink) {
  RTC_DCHECK(queue_->IsCurrent());
  if (sink_ == sink) {
    sink_ = nullptr;
  }
}

void ScreenCaptureSource::Start() {
  RTC_DCHECK(queue_->IsCurrent());
  if (running_) {
    return;
  }
  // The window geometry RenderDesktop draws assumes a canvas of at least
  // the size of the picture window plus its frame; a smaller native size
  // would have it write outside the buffer.
  RTC_CHECK_GE(options_.native_width, kPictureX + kPictureWidth + 12);
  RTC_CHECK_GE(options_.native_height, kWindowY + kWindowHeight + 12);
  running_ = true;
  desktop_ = I420Buffer::Create(options_.native_width, options_.native_height);

  // Static parts of the desktop, rendered once.
  wallpaper_ = I420Buffer::Create(options_.native_width, options_.native_height);
  for (int band = 0; band < 24; ++band) {
    const int y0 = band * options_.native_height / 24;
    const int y1 = (band + 1) * options_.native_height / 24;
    FillRect(wallpaper_, 0, y0, options_.native_width, y1 - y0,
             40 + band * 4, 120 + band, 150 - band);
  }
  document_ = I420Buffer::Create(kDocumentWidth, kDocumentHeight);
  FillRect(document_, 0, 0, kDocumentWidth, kDocumentHeight, 235);
  DrawText(document_, "NEARO REMOTE DESKTOP - MEETING NOTES", 60, 50, 6, 20,
           235);
  const char* words[] = {"THE",  "MULTIPATH", "SESSION",  "STRIPES", "VIDEO",
                         "OVER", "TEN",       "RELAY",    "PATHS",   "WITH",
                         "RTT",  "SIMILAR",   "BEFORE",   "LOSS",    "AND",
                         "KEEPS "};
  int y = 160;
  int line = 0;
  while (y + 40 < kDocumentHeight) {
    std::string text = Number(line, 3) + "  ";
    for (int word = 0; word < 6; ++word) {
      text += words[(line * 7 + word * 3) % 15];
      text += " ";
    }
    DrawText(document_, text, 60, y, 4, 30, 235);
    y += 44;
    ++line;
  }
  scoped_refptr<I420Buffer> photo =
      LoadI420(options_.photo_path, options_.photo_width, options_.photo_height);
  picture_ = I420Buffer::Create(kPictureWidth, kPictureHeight);
  if (photo != nullptr) {
    libyuv::I420Scale(photo->DataY(), photo->StrideY(), photo->DataU(),
                      photo->StrideU(), photo->DataV(), photo->StrideV(),
                      photo->width(), photo->height(), picture_->MutableDataY(),
                      picture_->StrideY(), picture_->MutableDataU(),
                      picture_->StrideU(), picture_->MutableDataV(),
                      picture_->StrideV(), kPictureWidth, kPictureHeight,
                      libyuv::kFilterBilinear);
  } else {
    picture_ = MakeProceduralPicture(0);
  }

  task_ = RepeatingTaskHandle::Start(
      queue_,
      [this]() {
        CaptureFrame();
        return TimeDelta::Micros(1000000 / capture_fps_);
      },
      TaskQueueBase::DelayPrecision::kLow, clock_);
}

void ScreenCaptureSource::Stop() {
  RTC_DCHECK(queue_->IsCurrent());
  task_.Stop();
  running_ = false;
}

void ScreenCaptureSource::CaptureFrame() {
  const Timestamp capture_time = clock_->CurrentTime();
  uint64_t frame_index = 0;
  {
    MutexLock lock(&lock_);
    frame_index = frames_captured_;
  }
  RenderDesktop(static_cast<int64_t>(frame_index), capture_time.ms());

  scoped_refptr<I420Buffer> output = I420Buffer::Create(out_width_, out_height_);
  if (out_width_ == options_.native_width &&
      out_height_ == options_.native_height) {
    libyuv::I420Copy(desktop_->DataY(), desktop_->StrideY(), desktop_->DataU(),
                     desktop_->StrideU(), desktop_->DataV(), desktop_->StrideV(),
                     output->MutableDataY(), output->StrideY(),
                     output->MutableDataU(), output->StrideU(),
                     output->MutableDataV(), output->StrideV(), out_width_,
                     out_height_);
  } else {
    libyuv::I420Scale(desktop_->DataY(), desktop_->StrideY(), desktop_->DataU(),
                      desktop_->StrideU(), desktop_->DataV(), desktop_->StrideV(),
                      options_.native_width, options_.native_height,
                      output->MutableDataY(), output->StrideY(),
                      output->MutableDataU(), output->StrideU(),
                      output->MutableDataV(), output->StrideV(), out_width_,
                      out_height_, libyuv::kFilterBox);
  }
  // RTP timestamps tick at 90 kHz from the capture clock, so every frame
  // carries a distinct timestamp and the receiver can tell them apart.
  const uint32_t rtp_timestamp = static_cast<uint32_t>(
      (capture_time.us() * 90000 + 500000) / 1000000);
  VideoFrame frame = VideoFrame::Builder()
                         .set_video_frame_buffer(output)
                         .set_timestamp_us(capture_time.us())
                         .set_rtp_timestamp(rtp_timestamp)
                         .set_rotation(kVideoRotation_0)
                         .build();
  {
    MutexLock lock(&lock_);
    capture_times_.emplace(rtp_timestamp, capture_time);
    capture_order_.push_back(rtp_timestamp);
    // Keep the whole session's history: the wire-to-capture alignment
    // matches displayed frames against it, and a displayed frame can lag
    // the capture by seconds at the top of the latency range.
    while (capture_order_.size() > (1 << 16)) {
      capture_times_.erase(capture_order_.front());
      capture_order_.pop_front();
    }
    ++frames_captured_;
  }
  if (sink_ != nullptr) {
    sink_->OnFrame(frame);
  }
}

void ScreenCaptureSource::RenderDesktop(int64_t frame_index, int64_t time_ms) {
  libyuv::I420Copy(wallpaper_->DataY(), wallpaper_->StrideY(),
                   wallpaper_->DataU(), wallpaper_->StrideU(),
                   wallpaper_->DataV(), wallpaper_->StrideV(),
                   desktop_->MutableDataY(), desktop_->StrideY(),
                   desktop_->MutableDataU(), desktop_->StrideU(),
                   desktop_->MutableDataV(), desktop_->StrideV(),
                   options_.native_width, options_.native_height);

  // Document window with a title bar; the page scrolls up and down.
  FillRect(desktop_, kWindowX - 12, kWindowY - 12, kWindowWidth + 24,
           kWindowHeight + 24, 40, 120, 140);
  FillRect(desktop_, kWindowX, kWindowY, kWindowWidth, 44, 200, 128, 128);
  DrawText(desktop_, "NOTES.TXT - EDITOR", kWindowX + 16, kWindowY + 8, 4, 20,
           200);
  const int page_height = kWindowHeight - 44;
  const int travel = kDocumentHeight - page_height;
  const int phase = static_cast<int>((frame_index * 3) % (2 * travel));
  document_scroll_ = phase < travel ? phase : 2 * travel - phase;
  // The page is as wide as the document, which is narrower than the
  // window; the gap reads as the scrollbar column.
  const int page_width = std::min(kWindowWidth, kDocumentWidth);
  Blit(document_, 0, document_scroll_, page_width, page_height, desktop_,
       kWindowX, kWindowY + 44);

  // Picture window: the picture changes now and then, and a selection
  // rectangle moves over it, as it would under a user's pointer.
  FillRect(desktop_, kPictureX - 12, kPictureY - 12, kPictureWidth + 24,
           kPictureHeight + 24, 40, 120, 140);
  if ((frame_index / 150) % 2 == 0) {
    Blit(picture_, 0, 0, kPictureWidth, kPictureHeight, desktop_, kPictureX,
         kPictureY);
  } else {
    // Zoomed copy of the middle of the picture.
    const int zoom_x = kPictureWidth / 8;
    const int zoom_y = kPictureHeight / 8;
    libyuv::I420Scale(
        picture_->DataY() + zoom_x + zoom_y * picture_->StrideY(),
        picture_->StrideY(),
        picture_->DataU() + zoom_x / 2 + zoom_y / 2 * picture_->StrideU(),
        picture_->StrideU(),
        picture_->DataV() + zoom_x / 2 + zoom_y / 2 * picture_->StrideV(),
        picture_->StrideV(), kPictureWidth - 2 * zoom_x,
        kPictureHeight - 2 * zoom_y,
        desktop_->MutableDataY() + kPictureX + kPictureY * desktop_->StrideY(),
        desktop_->StrideY(),
        desktop_->MutableDataU() + kPictureX / 2 + kPictureY / 2 * desktop_->StrideU(),
        desktop_->StrideU(),
        desktop_->MutableDataV() + kPictureX / 2 + kPictureY / 2 * desktop_->StrideV(),
        desktop_->StrideV(), kPictureWidth, kPictureHeight,
        libyuv::kFilterBilinear);
  }
  const int selection_x = kPictureX + 40 + static_cast<int>((frame_index * 5) % 900);
  const int selection_y = kPictureY + 60 + static_cast<int>((frame_index * 3) % 500);
  FillRect(desktop_, selection_x, selection_y, 260, 4, 240);
  FillRect(desktop_, selection_x, selection_y + 156, 260, 4, 240);
  FillRect(desktop_, selection_x, selection_y, 4, 160, 240);
  FillRect(desktop_, selection_x + 256, selection_y, 4, 160, 240);

  // Status line and cursor, placed relative to the canvas so that they
  // stay on screen for any native size the layout check allows.
  const std::string status =
      "FRAME " + Number(frame_index, 6) + "  T " +
      Number(time_ms / 1000, 3) + "." + Number((time_ms % 1000) / 10, 2) + " S" +
      "  CAPTURE " + std::to_string(out_width_) + "X" + std::to_string(out_height_);
  DrawText(desktop_, status, 160, options_.native_height - 140, 6, 240, 30);
  const int cursor_x =
      options_.native_width / 3 + static_cast<int>(
          options_.native_width / 4.0 * std::sin(frame_index / 17.0));
  const int cursor_y =
      (3 * options_.native_height) / 4 + static_cast<int>(
          options_.native_height / 8.0 * std::cos(frame_index / 23.0));
  FillRect(desktop_, cursor_x, cursor_y, 28, 44, 250, 128, 128);
  FillRect(desktop_, cursor_x + 28, cursor_y + 28, 16, 16, 250, 128, 128);
}

namespace {

// How far a wire stamp may sit from a capture stamp and still count as the
// same frame. The send pipeline rebuilds the RTP timestamps from the frame's
// NTP time in whole milliseconds at the moment the frame reaches the stream
// encoder (`VideoStreamEncoder::OnFrame`), so a wire stamp sits within a
// few milliseconds of its frame's capture stamp -- a fraction of the 3000
// tick (33 ms) capture interval, never ambiguous at this tolerance.
constexpr uint32_t kStampTolerance = 1200;  // ~13 ms at 90 kHz.

}  // namespace

// Nearest capture stamp within `kStampTolerance` of `local`, under an
// already-held lock.
std::optional<std::pair<uint32_t, Timestamp>>
ScreenCaptureSource::NearestCaptureStamp(uint32_t local) const {
  const auto next = capture_times_.upper_bound(local);
  std::optional<std::pair<uint32_t, Timestamp>> best;
  uint32_t best_distance = std::numeric_limits<uint32_t>::max();
  if (next != capture_times_.begin()) {
    const auto previous = std::prev(next);
    best = std::make_pair(previous->first, previous->second);
    best_distance = local - previous->first;
  }
  if (next != capture_times_.end() &&
      next->first - local < best_distance) {
    best = std::make_pair(next->first, next->second);
    best_distance = next->first - local;
  }
  if (best_distance <= kStampTolerance) {
    return best;
  }
  return std::nullopt;
}

bool ScreenCaptureSource::AlignWireTimestamps(
    std::span<const uint32_t> wire_stamps) {
  MutexLock lock(&lock_);
  if (wire_stamps.empty() || capture_times_.empty() ||
      wire_offset_.has_value()) {
    return wire_offset_.has_value();
  }
  // Try every captured stamp as the anchor of the first wire stamp and
  // keep the offset that lands the most wire stamps on a captured one.
  // The true offset hits (nearly) every stamp; a wrong one is off by
  // whole frames and hits none. Until enough stamps pin the offset down,
  // report "not learned" and let the caller retry with more stamps.
  const size_t candidates =
      std::min<size_t>(capture_times_.size(), 1 << 12);
  int best_hits = 0;
  int runner_up_hits = 0;
  std::optional<uint32_t> best_offset;
  auto anchor = capture_times_.begin();
  for (size_t j = 0; j < candidates; ++j, ++anchor) {
    // Unsigned arithmetic: the difference is taken modulo 2^32, exactly
    // how the sender wraps the stamps.
    const uint32_t offset = wire_stamps.front() - anchor->first;
    int hits = 0;
    for (const uint32_t wire : wire_stamps) {
      if (NearestCaptureStamp(wire - offset).has_value()) {
        ++hits;
      }
    }
    if (hits > best_hits) {
      runner_up_hits = best_hits;
      best_hits = hits;
      best_offset = offset;
    } else if (hits > runner_up_hits) {
      runner_up_hits = hits;
    }
    // Nothing beats an all-match; stop scanning once one is found.
    if (best_hits == static_cast<int>(wire_stamps.size())) {
      break;
    }
  }
  const int needed = std::max<int>(1, static_cast<int>(wire_stamps.size()) *
                                              9 / 10);
  if (best_hits < needed || best_hits - runner_up_hits < 2) {
    return false;
  }
  wire_offset_ = best_offset;
  return true;
}

std::optional<Timestamp> ScreenCaptureSource::CaptureTimeOf(
    uint32_t rtp_timestamp) const {
  MutexLock lock(&lock_);
  if (!wire_offset_.has_value() || capture_times_.empty()) {
    return std::nullopt;
  }
  // The wire stamps are the capture stamps plus the constant offset that
  // `AlignWireTimestamps` learned, plus a few milliseconds of quantization
  // from the whole-ms NTP clock the sender derives them from, so the match
  // is nearest-within-tolerance.
  const auto found = NearestCaptureStamp(rtp_timestamp - *wire_offset_);
  if (found.has_value()) {
    return found->second;
  }
  return std::nullopt;
}

uint64_t ScreenCaptureSource::frames_captured() const {
  MutexLock lock(&lock_);
  return frames_captured_;
}

}  // namespace testing
}  // namespace multipath
}  // namespace webrtc
