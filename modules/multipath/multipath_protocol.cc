/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/multipath/multipath_protocol.h"

#include "rtc_base/byte_order.h"
#include "rtc_base/checks.h"

namespace webrtc {
namespace multipath {
namespace {

void PutU8(BufferT<uint8_t>* out, uint8_t v) {
  out->AppendData(&v, 1);
}
void PutU16(BufferT<uint8_t>* out, uint16_t v) {
  uint8_t b[2];
  SetBE16(b, v);
  out->AppendData(b, 2);
}
void PutU32(BufferT<uint8_t>* out, uint32_t v) {
  uint8_t b[4];
  SetBE32(b, v);
  out->AppendData(b, 4);
}
void PutU64(BufferT<uint8_t>* out, uint64_t v) {
  uint8_t b[8];
  SetBE64(b, v);
  out->AppendData(b, 8);
}

template <typename T>
class Reader {
 public:
  explicit Reader(std::span<const uint8_t> data) : data_(data) {}

  bool U8(uint8_t* v) { return Read(v, 1); }
  bool U16(uint16_t* v) { return Read(v, 2); }
  bool U32(uint32_t* v) { return Read(v, 4); }
  bool U64(uint64_t* v) { return Read(v, 8); }
  size_t remaining() const { return data_.size() - pos_; }
  std::span<const uint8_t> Rest() { return data_.last(data_.size() - pos_); }

 private:
  template <typename V>
  bool Read(V* v, size_t width) {
    if (remaining() < width) {
      return false;
    }
    uint64_t acc = 0;
    for (size_t i = 0; i < width; ++i) {
      acc = (acc << 8) | data_[pos_ + i];
    }
    pos_ += width;
    *v = static_cast<V>(acc);
    return true;
  }

  std::span<const uint8_t> data_;
  size_t pos_ = 0;
};

}  // namespace

void WritePathFrameHeader(const PathFrameHeader& header,
                          std::span<const uint8_t> payload,
                          BufferT<uint8_t>* frame) {
  RTC_CHECK_LE(payload.size(), 0xFFFFu)
      << "A datagram does not fit the 16 bit payload length.";
  frame->Clear();
  frame->EnsureCapacity(payload.size() + kPathFrameHeaderSize);
  PutU8(frame, kPathFrameMagic);
  PutU8(frame, static_cast<uint8_t>(header.type));
  PutU16(frame, header.path_seq);
  PutU16(frame, static_cast<uint16_t>(payload.size()));
  PutU32(frame, header.session_id);
  frame->AppendData(payload);
}

bool ParsePathFrameHeader(std::span<const uint8_t> frame,
                          PathFrameHeader* header,
                          std::span<const uint8_t>* payload) {
  if (frame.size() < kPathFrameHeaderSize || frame[0] != kPathFrameMagic) {
    return false;
  }
  Reader<uint8_t> reader(frame);
  uint8_t magic = 0;
  uint8_t type = 0;
  if (!reader.U8(&magic) || !reader.U8(&type) ||
      !reader.U16(&header->path_seq) || !reader.U16(&header->payload_length) ||
      !reader.U32(&header->session_id)) {
    return false;
  }
  if (header->payload_length != frame.size() - kPathFrameHeaderSize) {
    return false;
  }
  if (type > static_cast<uint8_t>(PathFrameType::kHealth)) {
    return false;
  }
  header->type = static_cast<PathFrameType>(type);
  *payload = frame.last(frame.size() - kPathFrameHeaderSize);
  return true;
}

void WriteHandshake(const HandshakeMessage& message,
                    BufferT<uint8_t>* out) {
  out->Clear();
  PutU64(out, message.session_epoch_us);
  PutU8(out, message.step);
  PutU8(out, message.total_steps);
}

bool ParseHandshake(std::span<const uint8_t> payload,
                    HandshakeMessage* message) {
  if (payload.size() != kHandshakeSize) {
    return false;
  }
  Reader<uint8_t> reader(payload);
  return reader.U64(&message->session_epoch_us) &&
         reader.U8(&message->step) && reader.U8(&message->total_steps) &&
         message->total_steps > 0 && message->step < message->total_steps;
}

void WritePing(const PingMessage& message, BufferT<uint8_t>* out) {
  out->Clear();
  PutU32(out, message.seq);
  PutU64(out, static_cast<uint64_t>(message.send_time_us));
}

bool ParsePing(std::span<const uint8_t> payload, PingMessage* message) {
  if (payload.size() != kPingSize) {
    return false;
  }
  Reader<uint8_t> reader(payload);
  uint64_t send_time = 0;
  if (!reader.U32(&message->seq) || !reader.U64(&send_time)) {
    return false;
  }
  message->send_time_us = static_cast<int64_t>(send_time);
  return true;
}

void WritePingEcho(const PingEchoMessage& message,
                   BufferT<uint8_t>* out) {
  out->Clear();
  PutU32(out, message.seq);
  PutU64(out, static_cast<uint64_t>(message.send_time_us));
  PutU64(out, static_cast<uint64_t>(message.recv_time_us));
}

bool ParsePingEcho(std::span<const uint8_t> payload,
                   PingEchoMessage* message) {
  if (payload.size() != kPingEchoSize) {
    return false;
  }
  Reader<uint8_t> reader(payload);
  uint64_t send_time = 0;
  uint64_t recv_time = 0;
  if (!reader.U32(&message->seq) || !reader.U64(&send_time) ||
      !reader.U64(&recv_time)) {
    return false;
  }
  message->send_time_us = static_cast<int64_t>(send_time);
  message->recv_time_us = static_cast<int64_t>(recv_time);
  return true;
}

void WriteReport(const PathReportMessage& message,
                 BufferT<uint8_t>* out) {
  out->Clear();
  PutU32(out, message.first_seq);
  PutU32(out, message.expected);
  PutU32(out, message.received);
  PutU64(out, message.received_bytes);
  PutU64(out, message.probe_bytes);
  PutU64(out, static_cast<uint64_t>(message.report_time_us));
}

bool ParseReport(std::span<const uint8_t> payload,
                 PathReportMessage* message) {
  if (payload.size() != kReportSize) {
    return false;
  }
  Reader<uint8_t> reader(payload);
  uint64_t report_time = 0;
  if (!reader.U32(&message->first_seq) || !reader.U32(&message->expected) ||
      !reader.U32(&message->received) ||
      !reader.U64(&message->received_bytes) ||
      !reader.U64(&message->probe_bytes) || !reader.U64(&report_time)) {
    return false;
  }
  message->report_time_us = static_cast<int64_t>(report_time);
  return message->received <= message->expected;
}

void WriteFrameHealth(const FrameHealthMessage& message,
                      BufferT<uint8_t>* out) {
  out->Clear();
  PutU64(out, message.frames_released);
  PutU64(out, message.frames_complete);
  PutU64(out, message.frames_repaired);
  PutU64(out, message.frames_incomplete);
  PutU32(out, message.incomplete_run);
  PutU16(out, message.health_per_mille);
  PutU16(out, message.window_frames);
  PutU16(out, message.incomplete_window);
  PutU16(out, message.pli_window);
  PutU16(out, message.decode_per_mille);
  PutU64(out, static_cast<uint64_t>(message.delay_min_ms));
  PutU64(out, static_cast<uint64_t>(message.delay_max_ms));
  PutU64(out, static_cast<uint64_t>(message.report_time_us));
}

bool ParseFrameHealth(std::span<const uint8_t> payload,
                      FrameHealthMessage* message) {
  if (payload.size() != kFrameHealthSize) {
    return false;
  }
  Reader<uint8_t> reader(payload);
  uint64_t report_time = 0;
  uint64_t delay_min = 0;
  uint64_t delay_max = 0;
  if (!reader.U64(&message->frames_released) ||
      !reader.U64(&message->frames_complete) ||
      !reader.U64(&message->frames_repaired) ||
      !reader.U64(&message->frames_incomplete) ||
      !reader.U32(&message->incomplete_run) ||
      !reader.U16(&message->health_per_mille) ||
      !reader.U16(&message->window_frames) ||
      !reader.U16(&message->incomplete_window) ||
      !reader.U16(&message->pli_window) ||
      !reader.U16(&message->decode_per_mille) || !reader.U64(&delay_min) ||
      !reader.U64(&delay_max) || !reader.U64(&report_time)) {
    return false;
  }
  // The delays are signed (the stamp base can sit past the clock); they
  // rode the wire as their two's complement bit pattern.
  message->delay_min_ms = static_cast<int64_t>(delay_min);
  message->delay_max_ms = static_cast<int64_t>(delay_max);
  message->report_time_us = static_cast<int64_t>(report_time);
  // The classes of frames partition `released`, the share is a share, and
  // the delay window is ordered.
  return message->frames_complete <= message->frames_released &&
         message->frames_repaired <= message->frames_complete &&
         message->frames_incomplete <= message->frames_released &&
         message->health_per_mille <= 1000 &&
         message->window_frames <= message->frames_released &&
         message->incomplete_window <= message->window_frames &&
         message->delay_min_ms <= message->delay_max_ms;
}

void WriteParityHeader(const ParityMessage& message,
                       BufferT<uint8_t>* out) {
  out->Clear();
  PutU32(out, message.ssrc);
  PutU32(out, message.rtp_timestamp);
  PutU16(out, message.first_seq);
  PutU16(out, message.media_count);
  PutU16(out, message.parity_count);
  PutU16(out, message.parity_index);
  PutU16(out, message.symbol_length);
  PutU16(out, message.last_packet_length);
  PutU8(out, message.last_group_of_frame ? 1 : 0);
  // Pad to the fixed header size so the format can grow.
  PutU8(out, 0);
}

bool ParseParityHeader(std::span<const uint8_t> payload,
                       ParityMessage* message,
                       std::span<const uint8_t>* symbol) {
  if (payload.size() < kParityHeaderSize) {
    return false;
  }
  Reader<uint8_t> reader(payload);
  uint8_t last = 0;
  uint8_t reserved = 0;
  if (!reader.U32(&message->ssrc) || !reader.U32(&message->rtp_timestamp) ||
      !reader.U16(&message->first_seq) ||
      !reader.U16(&message->media_count) ||
      !reader.U16(&message->parity_count) ||
      !reader.U16(&message->parity_index) ||
      !reader.U16(&message->symbol_length) ||
      !reader.U16(&message->last_packet_length) || !reader.U8(&last) ||
      !reader.U8(&reserved)) {
    return false;
  }
  message->last_group_of_frame = last == 1;
  *symbol = reader.Rest();
  return message->media_count > 0 && message->parity_count > 0 &&
         message->parity_index < message->parity_count &&
         static_cast<size_t>(message->media_count) +
                 message->parity_count <=
             255 &&
         message->symbol_length > 0 &&
         symbol->size() == message->symbol_length;
}

void WriteInput(uint32_t seq,
                int64_t send_time_us,
                std::span<const uint8_t> body,
                BufferT<uint8_t>* out) {
  out->Clear();
  PutU32(out, seq);
  PutU64(out, static_cast<uint64_t>(send_time_us));
  out->AppendData(body);
}

bool ParseInput(std::span<const uint8_t> payload,
                InputMessage* message,
                std::span<const uint8_t>* body) {
  if (payload.size() < kInputHeaderSize) {
    return false;
  }
  Reader<uint8_t> reader(payload);
  uint64_t send_time = 0;
  if (!reader.U32(&message->seq) || !reader.U64(&send_time)) {
    return false;
  }
  message->send_time_us = static_cast<int64_t>(send_time);
  *body = reader.Rest();
  return true;
}

void WriteInputAck(uint32_t seq, BufferT<uint8_t>* out) {
  out->Clear();
  PutU32(out, seq);
}

bool ParseInputAck(std::span<const uint8_t> payload, uint32_t* seq) {
  if (payload.size() != kInputAckSize) {
    return false;
  }
  Reader<uint8_t> reader(payload);
  return reader.U32(seq);
}

}  // namespace multipath
}  // namespace webrtc
