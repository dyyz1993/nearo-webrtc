/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree.  An additional intellectual property grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_MULTIPATH_PATH_SESSION_H_
#define MODULES_MULTIPATH_PATH_SESSION_H_

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "api/call/transport.h"
#include "api/field_trials_view.h"
#include "api/task_queue/pending_task_safety_flag.h"
#include "api/units/timestamp.h"
#include "call/packet_receiver.h"
#include "modules/multipath/multipath_network_controller.h"
#include "modules/multipath/multipath_protocol.h"
#include "modules/multipath/path_controller.h"
#include "modules/multipath/path_reassembler.h"
#include "modules/multipath/path_scheduler.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/task_utils/repeating_task.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {
class Call;
class RtpHeaderExtensionMap;
}

namespace webrtc {
namespace multipath {

// Carries datagrams of one path between the two endpoints. The test harness
// implements it with the simulated path network; a deployed build binds each
// path to its own socket or relay transport.
class PathLink {
 public:
  virtual ~PathLink() = default;
  // Sends one datagram on `path_id`. Returns false when the path is down.
  virtual bool SendDatagram(const std::string& path_id,
                            std::span<const uint8_t> datagram) = 0;
};

// Receives the control input the peer sent (controller to controlled side).
class ControlInputReceiver {
 public:
  virtual ~ControlInputReceiver() = default;
  virtual void OnControlInput(std::span<const uint8_t> body,
                              Timestamp send_time,
                              Timestamp arrival) = 0;
};

// Per path counters of this endpoint's own sends and receives.
struct PathWireStats {
  std::string id;
  uint64_t tx_packets = 0;
  uint64_t tx_bytes = 0;
  uint64_t rx_packets = 0;
  uint64_t rx_bytes = 0;
  // Lost on the way to the peer, as its reports say.
  uint64_t lost_packets = 0;
  uint32_t expected_packets = 0;
};

struct ControlInputStats {
  // Sending side.
  uint64_t sent = 0;       // Distinct inputs handed to the channel.
  uint64_t copies = 0;     // Transmissions, redundancy and ARQ included.
  uint64_t acked = 0;
  uint64_t expired = 0;
  // Receiving side.
  uint64_t received = 0;
  uint64_t duplicates = 0;
  int64_t latency_sum_ms = 0;
  int64_t latency_max_ms = 0;
};

struct SessionStats {
  std::vector<PathSnapshot> paths;
  std::vector<PathWireStats> wire;
  SchedulerStats scheduler;
  ReassemblerStats reassembler;
  ControlInputStats input;
  int aggregate_rate_kbps = 0;
  int encoder_target_kbps = 0;
  int media_rate_cap_kbps = 0;
  QualityTarget quality;
  std::vector<QualityChange> quality_changes;
  double erasure_loss = 0;
  double path_loss = 0;
  TimeDelta round_trip_time = TimeDelta::Zero();
  bool media_ready = false;
  bool direct_failed = false;
  size_t active_count = 0;
  Timestamp connect_start = Timestamp::MinusInfinity();
  Timestamp first_path_ready = Timestamp::MinusInfinity();
  uint64_t rtcp_received = 0;
  uint64_t rtcp_duplicates = 0;
};

struct MultipathSessionConfig {
  std::string name;
  // Identifies this endpoint's frames on the wire.
  uint32_t session_id = 0;
  Clock* clock = nullptr;
  // Queue every method of the session has to run on.
  TaskQueueBase* queue = nullptr;
  const FieldTrialsView* field_trials = nullptr;
  PathLink* link = nullptr;
  // Receives the peer's RTP and RTCP: `Call::Receiver()` of the local call.
  PacketReceiver* receiver = nullptr;
  // Extension map the receiver uses to parse RTP.
  const RtpHeaderExtensionMap* rtp_extensions = nullptr;
  // Local call, told about RTP packets that left: `Call::OnSentPacket`.
  Call* call = nullptr;
  // Media stream this endpoint sends (0 / -1 when it only receives).
  uint32_t send_media_ssrc = 0;
  int send_media_payload_type = -1;
  int send_rtx_payload_type = -1;
  // Media stream this endpoint receives, protected by the erasure code.
  uint32_t receive_media_ssrc = 0;
  int receive_media_payload_type = -1;

  PathControllerConfig controller;
  PathScheduler::Config scheduler;
  ReassemblerConfig reassembler;
  int control_interval_ms = 25;
  int report_interval_ms = 20;
  int ping_interval_ms = 10;
  int ping_interval_idle_ms = 40;
  int input_retry_ms = 15;
  int input_lifetime_ms = 200;
};

// One endpoint of a multipath session.
//
// `MultipathSession` is the `webrtc::Transport` a `Call` sends through and
// the packet source it receives from. It owns the three parts of the path
// pipeline:
//   send:    Call -> PathScheduler -> N paths
//   receive: N paths -> PathReassembler -> Call::Receiver()
//   control: PathController (probing, selection, rates, quality)
// and speaks the multipath wire protocol between the endpoints: path
// handshake, round trip pings, per path receive reports, erasure coded
// parity and a sequence numbered control input channel with its own ARQ.
//
// Methods are called on `queue` unless noted.
class MultipathSession : public Transport,
                         private PathController::Sink,
                         public MultipathRateSource {
 public:
  explicit MultipathSession(MultipathSessionConfig config);
  ~MultipathSession() override;

  // webrtc::Transport, called by the Call on `queue`.
  bool SendRtp(std::span<const uint8_t> packet,
               const PacketOptions& options) override;
  bool SendRtcp(std::span<const uint8_t> packet,
                const PacketOptions& options) override;

  // The Call and its packet receiver exist only once the Call was created,
  // which needs the session's network controller factory first.
  void set_call(Call* call) { config_.call = call; }
  void set_receiver(PacketReceiver* receiver) {
    config_.receiver = receiver;
  }

  void AddCandidatePath(const std::string& path_id, bool is_direct);
  // Starts the handshake on every candidate path.
  void Start();
  // Stops all periodic work. No further packets are accepted.
  void Stop();

  // A datagram arrived on `path_id`.
  void OnDatagram(const std::string& path_id,
                  std::span<const uint8_t> datagram);

  // Control input: highest priority, redundant, reliable.
  void SendControlInput(std::span<const uint8_t> body);
  void SetControlInputReceiver(ControlInputReceiver* receiver);

  // MultipathRateSource: safe to call from any thread.
  int EncoderTargetKbps() const override;
  int AggregateRateKbps() const override;
  double LossRatio() const override;
  TimeDelta RoundTripTime() const override;

  // Snapshot for logging and tests, safe to call from any thread.
  SessionStats GetStats() const;
  // Latency samples of received control input (arrival minus send time),
  // in milliseconds, in arrival order. Hands the samples to the caller.
  std::vector<int64_t> TakeInputLatencySamples();

  MultipathNetworkControllerFactory* network_controller_factory() {
    return &network_controller_factory_;
  }
  const MultipathSessionConfig& config() const { return config_; }

 private:
  struct PathState {
    // Sending.
    uint16_t next_seq = 0;
    uint64_t tx_packets = 0;
    uint64_t tx_bytes = 0;
    int64_t next_ping_ms = 0;
    int64_t next_report_ms = 0;
    // Receiving.
    bool rx_started = false;
    uint16_t first_seq = 0;
    uint16_t highest_seq = 0;
    uint32_t expected = 0;
    uint32_t received = 0;
    uint64_t rx_bytes = 0;
    // Of rx_bytes, what arrived as kProbe padding, reported to the peer so
    // its capacity probe verdicts can read the probe alone.
    uint64_t rx_probe_bytes = 0;
    uint64_t bitmap = 0;  // Sequence numbers below the highest one.
    uint8_t handshake_acked_step = 0;
    bool handshake_ack_sent = false;
  };

  struct PendingInput {
    uint32_t sequence;
    Buffer payload;
    int64_t send_time_ms;
    int64_t last_send_ms;
  };

  // PathController::Sink
  void SendHandshake(const std::string& path_id,
                     uint8_t step,
                     uint8_t total_steps) override;

  bool SendOnPath(const std::string& path_id,
                  PathFrameType type,
                  std::span<const uint8_t> payload);
  size_t SendRedundant(PathFrameType type, std::span<const uint8_t> payload);
  PathState& Path(const std::string& path_id);

  void OnHandshakeReceived(const std::string& path_id,
                           std::span<const uint8_t> payload);
  void OnHandshakeAcknowledged(const std::string& path_id,
                               std::span<const uint8_t> payload,
                               Timestamp now);
  void OnInput(const std::string& path_id,
               std::span<const uint8_t> payload,
               Timestamp arrival);
  void OnInputAck(std::span<const uint8_t> payload);
  void DeliverRtp(std::span<const uint8_t> rtp,
                  Timestamp arrival,
                  bool recovered);

  void ControlTick();
  void SendPingsAndReports(Timestamp now);
  void MaintainControlInput(Timestamp now);
  void ApplyControllerOutput();
  void Pump(Timestamp now);
  void SchedulePump(Timestamp next, Timestamp now);
  void UpdateSnapshot();

  MultipathSessionConfig config_;
  PathLink* const link_;
  PathController controller_;
  PathScheduler scheduler_;
  PathReassembler reassembler_;
  MultipathNetworkControllerFactory network_controller_factory_;
  ControlInputReceiver* input_receiver_ = nullptr;

  std::map<std::string, PathState> paths_;
  bool started_ = false;
  bool stopped_ = false;
  // Posted pump tasks hold only a weak claim on this object; the flag
  // cancels the ones that outlive it.
  ScopedTaskSafety safety_;
  RepeatingTaskHandle control_task_;
  bool pump_posted_ = false;
  std::optional<uint32_t> peer_session_id_;
  int64_t session_epoch_us_ = 0;
  Timestamp connect_start_ = Timestamp::MinusInfinity();

  uint32_t ping_sequence_ = 0;
  // Control input channel.
  uint32_t input_sequence_ = 0;
  std::deque<PendingInput> pending_input_;
  uint32_t rx_input_highest_ = 0;
  bool rx_input_started_ = false;
  uint64_t rx_input_bitmap_ = 0;
  ControlInputStats input_stats_;
  std::vector<int64_t> input_latency_ms_;

  // RTCP is sent twice on different paths; the second copy is dropped.
  std::unordered_map<uint64_t, int64_t> rtcp_seen_;
  uint64_t rtcp_received_ = 0;
  uint64_t rtcp_duplicates_ = 0;

  // Encoder target with scheduler queue pushback.
  double queue_time_ewma_ms_ = 0;

  mutable Mutex stats_mutex_;
  SessionStats stats_;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_SESSION_H_
