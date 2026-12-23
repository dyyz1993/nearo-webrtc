/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_MULTIPATH_PROTOCOL_H_
#define MODULES_MULTIPATH_MULTIPATH_PROTOCOL_H_

#include <cstdint>

#include <span>
#include "rtc_base/buffer.h"
#include "rtc_base/byte_order.h"

namespace webrtc {
namespace multipath {

// Wire format of the multipath transport.
//
// Every datagram that leaves a path (RTP, RTCP or a multipath control
// message) is wrapped in a PathFrameHeader. The header is what makes a
// bundle of sockets behave as one schedulable transport: `path_seq` gives
// each path its own loss accounting, `session_id` rejects stray packets and
// `type` lets the receiver side pull parity and control messages out of the
// media stream before they reach the RTP stack.
//
// In a deployed build the frame travels inside the path's own secure
// transport (one DTLS/SRTP session per relay or direct path). The erasure
// code therefore operates on ciphertext, which is equivalent since it is
// systematic.

enum class PathFrameType : uint8_t {
  kRtp = 0,          // RTP from the Call: media or RTX.
  kRtcp = 1,         // RTCP from the Call.
  kHandshake = 2,    // Path setup: one message per round trip.
  kHandshakeAck = 3,
  kPing = 4,         // Round trip probe.
  kPingEcho = 5,
  kReport = 6,       // Per-path receive accounting.
  kParity = 7,       // Reed-Solomon parity for a group of media packets.
  kProbe = 8,        // Bandwidth probe (padding).
  kInput = 9,        // Control input, highest priority.
  kInputAck = 10,
  kHealth = 11,      // Frame level receive health of the media stream.
};

constexpr uint8_t kPathFrameMagic = 0x4E;  // RTP version 0, never RTP/RTCP.
constexpr size_t kPathFrameHeaderSize = 10;

struct PathFrameHeader {
  PathFrameType type = PathFrameType::kProbe;
  uint16_t path_seq = 0;
  uint16_t payload_length = 0;
  uint32_t session_id = 0;
};

// Appends the wire header for `payload` to `frame`.
void WritePathFrameHeader(const PathFrameHeader& header,
                          std::span<const uint8_t> payload,
                          BufferT<uint8_t>* frame);

// Returns false when `frame` is too short or not a multipath frame.
bool ParsePathFrameHeader(std::span<const uint8_t> frame,
                          PathFrameHeader* header,
                          std::span<const uint8_t>* payload);

// kHandshake / kHandshakeAck
struct HandshakeMessage {
  uint64_t session_epoch_us = 0;
  uint8_t step = 0;        // Zero based round trip counter.
  uint8_t total_steps = 0;
};
constexpr size_t kHandshakeSize = 10;
void WriteHandshake(const HandshakeMessage& message, BufferT<uint8_t>* out);
bool ParseHandshake(std::span<const uint8_t> payload,
                    HandshakeMessage* message);

// kPing
struct PingMessage {
  uint32_t seq = 0;
  int64_t send_time_us = 0;
};
constexpr size_t kPingSize = 12;
void WritePing(const PingMessage& message, BufferT<uint8_t>* out);
bool ParsePing(std::span<const uint8_t> payload, PingMessage* message);

// kPingEcho
struct PingEchoMessage {
  uint32_t seq = 0;
  int64_t send_time_us = 0;  // Copied from the ping.
  int64_t recv_time_us = 0;  // Receiver clock.
};
constexpr size_t kPingEchoSize = 20;
void WritePingEcho(const PingEchoMessage& message,
                   BufferT<uint8_t>* out);
bool ParsePingEcho(std::span<const uint8_t> payload,
                   PingEchoMessage* message);

// kReport: cumulative receive counters of one path, in the receiver's
// sequence space. Within a single path packets are delivered in order, so
// `expected - received` is exactly the number of packets lost on that path.
struct PathReportMessage {
  uint32_t first_seq = 0;    // First path_seq seen on this path.
  uint32_t expected = 0;     // highest_seq - first_seq + 1.
  uint32_t received = 0;     // Distinct path_seq received.
  uint64_t received_bytes = 0;
  // Of received_bytes, what arrived as kProbe padding: the capacity probe
  // verdicts read this so that the media a path happens to carry in the
  // same window cannot inflate its measurement.
  uint64_t probe_bytes = 0;
  int64_t report_time_us = 0;
};
constexpr size_t kReportSize = 36;
void WriteReport(const PathReportMessage& message, BufferT<uint8_t>* out);
bool ParseReport(std::span<const uint8_t> payload,
                 PathReportMessage* message);

// kHealth: frame level receive health of the protected media stream, sent
// by the endpoint that receives it to the endpoint that sends it, next to
// the per path reports and on the same interval. The counters are
// cumulative in the receiver's frame space, with the same discipline as the
// report's packet counters: the sender windows them across messages, and a
// sample whose cumulative counters do not advance on the freshest one is a
// duplicate (every active path carries the same message) or a late arrival.
//
// `health_per_mille` is the derived share the receiver computed for its own
// sliding window: the fraction of the frames of the window that were
// released complete (parity repair included). `window_frames` says how many
// frames the share covers; a message with 0 carries no evidence and is
// neither health nor sickness, which is how the sender's own empty
// reassembler reads.
struct FrameHealthMessage {
  uint64_t frames_released = 0;
  uint64_t frames_complete = 0;    // Every media packet (parity included).
  uint64_t frames_repaired = 0;    // Of the complete ones, saved by parity.
  uint64_t frames_incomplete = 0;  // Released with a gap for RTX.
  uint32_t incomplete_run = 0;     // Consecutive incomplete at the tail.
  uint16_t health_per_mille = 1000;
  uint16_t window_frames = 0;
  // Of the window's frames, how many were released with a gap. A gap
  // release does not cost one frame of picture: the receiver drops the
  // frame's dependents until RTX fills the gap, so the sender prices the
  // count against `window_frames`, not against the plain share.
  uint16_t incomplete_window = 0;
  // Picture loss requests the receiver's decoder made inside the window
  // (RTCP PLI/FIR): the frame health of the picture, past the wire.
  uint16_t pli_window = 0;
  // Share of the window's released frames the receiver's decoder rendered,
  // in per mille. 0xFFFF when the receiver has no render feed: a stream
  // that was released nothing, or a build without the feed, judges
  // neither health nor sickness.
  uint16_t decode_per_mille = 0xFFFF;
  // Transport delay of the window's frames (release time minus wire RTP
  // timestamp, ms), smallest and largest of the window. Only their
  // difference is meaningful: the stamp base is unknown at the receiver.
  int64_t delay_min_ms = 0;
  int64_t delay_max_ms = 0;
  int64_t report_time_us = 0;
};
constexpr size_t kFrameHealthSize = 70;
void WriteFrameHealth(const FrameHealthMessage& message,
                      BufferT<uint8_t>* out);
bool ParseFrameHealth(std::span<const uint8_t> payload,
                      FrameHealthMessage* message);

// kParity: Reed-Solomon parity packet for the media group
// [first_seq, first_seq + media_count).
struct ParityMessage {
  uint32_t ssrc = 0;
  uint32_t rtp_timestamp = 0;
  uint16_t first_seq = 0;
  uint16_t media_count = 0;
  uint16_t parity_count = 0;
  uint16_t parity_index = 0;
  uint16_t symbol_length = 0;
  uint16_t last_packet_length = 0;  // 0 when the last media packet is full.
  bool last_group_of_frame = false;
};
constexpr size_t kParityHeaderSize = 22;
void WriteParityHeader(const ParityMessage& message, BufferT<uint8_t>* out);
// `payload` must outlive the returned view.
bool ParseParityHeader(std::span<const uint8_t> payload,
                       ParityMessage* message,
                       std::span<const uint8_t>* symbol);

// kInput / kInputAck: sequence numbered control input with its own ARQ.
struct InputMessage {
  uint32_t seq = 0;
  int64_t send_time_us = 0;
};
constexpr size_t kInputHeaderSize = 12;
constexpr size_t kInputAckSize = 4;
void WriteInput(uint32_t seq,
                int64_t send_time_us,
                std::span<const uint8_t> body,
                BufferT<uint8_t>* out);
bool ParseInput(std::span<const uint8_t> payload,
                InputMessage* message,
                std::span<const uint8_t>* body);
void WriteInputAck(uint32_t seq, BufferT<uint8_t>* out);
bool ParseInputAck(std::span<const uint8_t> payload, uint32_t* seq);

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_MULTIPATH_PROTOCOL_H_
