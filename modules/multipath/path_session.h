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
#include "modules/multipath/path_pool.h"
#include "modules/multipath/path_reassembler.h"
#include "modules/multipath/path_scheduler.h"
#include "modules/multipath/usage_tracker.h"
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
  // Derived frame health of this endpoint's own reassembler over its
  // sliding window. Real on the endpoint that receives the media, an empty
  // window (share 1, no frames) on the one that sends it.
  ReceiveHealthStats receive_health;
  // Picture loss requests this endpoint's own decoder made (RTCP PLI/FIR),
  // cumulative and inside the health window. A stream the decoder cannot
  // keep whole asks for keyframes continuously; a stream it can decode
  // almost never does.
  uint64_t picture_loss_requests = 0;
  uint32_t picture_loss_window = 0;
  // Share of the frames released to the RTP stack inside the window that
  // the decoder rendered (OnRenderedFrames feed). -1 until the feed
  // produced a window with frames in it.
  double decode_health_ratio = -1.0;
  ControlInputStats input;
  int aggregate_rate_kbps = 0;
  int encoder_target_kbps = 0;
  int media_rate_cap_kbps = 0;
  QualityTarget quality;
  // The budget the quality policy's switch decisions read this tick
  // (filtered), and the parity + rtx + control it priced the budget
  // against. Evidence for every rung the ladder moved.
  int policy_budget_kbps = 0;
  int policy_overhead_kbps = 0;
  // What the path estimator did to itself and to the set (backoffs by
  // strength, cap writes by cause, group probe verdicts, dissolves,
  // demotions and readmissions), for the attribution of every usable
  // dip and every rung the ladder moved.
  EstimateCounters estimate_counters;
  std::vector<QualityChange> quality_changes;
  // Every rung the fps ladder gave up or climbed, with the budget that
  // decided it, cumulative since connect.
  std::vector<FpsChange> fps_changes;
  // The frame health the quality policy reads on this tick: what the peer
  // reported, on the media sender. Share -1 until the first report that
  // carried frames.
  double policy_receive_health = -1.0;
  uint32_t policy_receive_health_run = 0;
  int64_t policy_receive_delay_spread_ms = 0;
  uint32_t policy_receive_plis = 0;
  uint32_t policy_receive_window_frames = 0;
  uint32_t policy_receive_incomplete = 0;
  double policy_receive_decode_ratio = -1.0;
  // True while the health hold of the quality policy is on: the resolution
  // ladder may not climb. Timeline evidence for the upgrade latency
  // attribution.
  bool policy_health_hold = false;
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
  // Repair requests received from the peer: RTCP generic NACKs and
  // PLI/FIR key frame requests.
  uint64_t nack_received = 0;
  uint64_t pli_received = 0;
  // Key frame rescues this endpoint's dead gap watchdog sent.
  uint64_t keyframe_requests_sent = 0;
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
  // Dead gap rescue (see `ReassemblerConfig::dead_gap_timeout_ms`): the
  // session calls this on its queue when a released gap outlived the RTX
  // path - rate limited to one request per watchdog window. It runs in
  // the middle of the datagram handling that found the dead gap, so it
  // must be cheap and non-reentrant: a receiver that answers with an RTCP
  // PLI through a transport that defers the send is fine.
  std::function<void()> request_key_frame;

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
                         public PathPool::Sink,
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

  // Send quota of a leased path, kbps; 0 = unlimited. See
  // `PathController::SetPathQuota`: the clamp lands in the rate output, so
  // shaping and encoder target move together.
  void SetPathQuota(const std::string& path_id, int quota_kbps) override;
  // Session level total quota over all leased paths, kbps; 0 = none.
  void SetTotalQuotaKbps(int quota_kbps) override;
  // The path's lease is gone: quota 0, retired, no handshake restarts. The
  // path itself stays - a lease does not delete paths.
  void RetirePath(const std::string& path_id) override;

  // A datagram arrived on `path_id`.
  void OnDatagram(const std::string& path_id,
                  std::span<const uint8_t> datagram);

  // Test seam: runs one control pass at the clock's current time, starting
  // the control plane if needed. Lets a test drive the periodic work of a
  // session whose repeating task would need a real queue and real time.
  void TickForTest();

  // Control input: highest priority, redundant, reliable.
  void SendControlInput(std::span<const uint8_t> body);
  void SetControlInputReceiver(ControlInputReceiver* receiver);

  // MultipathRateSource: safe to call from any thread.
  int EncoderTargetKbps() const override;
  int AggregateRateKbps() const override;
  double LossRatio() const override;
  TimeDelta RoundTripTime() const override;

  // The receiving endpoint's decode side, feeding its render counter
  // (cumulative frames the decoder rendered). The wire counters cannot see
  // the one failure that matters - frames that arrive complete and on time
  // and are still not shown - because that verdict happens in the frame
  // buffer and the decoder, one layer above this session. Whoever builds
  // the receiving Call owns that truth and reports it here; in the test
  // harness that is the receive stream's `frames_rendered`, sampled every
  // 250 ms. The session windows it against the frames it released to the
  // RTP stack and reports the ratio to the peer in the health message.
  // Safe to call from any thread.
  void OnRenderedFrames(uint64_t cumulative_rendered, Timestamp now);

  // Snapshot for logging and tests, safe to call from any thread.
  SessionStats GetStats() const;
  // Latency samples of received control input (arrival minus send time),
  // in milliseconds, in arrival order. Hands the samples to the caller.
  std::vector<int64_t> TakeInputLatencySamples();

  MultipathNetworkControllerFactory* network_controller_factory() {
    return &network_controller_factory_;
  }
  const MultipathSessionConfig& config() const { return config_; }

  // PathPool::Sink: the seam a `PathPool` applies leases through. All of
  // this runs on `queue`.
  bool HasPath(const std::string& path_id) const override;
  void AddLeasedCandidate(const LeasedPath& path) override;
  void ReviveLeasedCandidate(const LeasedPath& path) override;
  std::optional<UsageReport> CollectUsage(int64_t window_ms) override;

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
  // Counts the picture loss requests (RTCP PLI/FIR) of one RTCP compound
  // the local decoder sent, and remembers when they happened for the
  // health window.
  void CountPictureLoss(std::span<const uint8_t> packet, Timestamp now);
  // Counts NACK and PLI packets of one RTCP compound we received from the
  // peer: the repair requests the media sender's side can see.
  void CountRtcpFeedback(std::span<const uint8_t> packet);
  // Requests still inside the health window, pruning the ones that aged
  // out.
  uint64_t PictureLossWindow(Timestamp now);
  // Share of the window's released frames the decoder rendered, from the
  // OnRenderedFrames feed; -1 while there is no feed or no window worth
  // judging.
  double DecodeHealthRatio(Timestamp now);
  void DeliverRtp(std::span<const uint8_t> rtp,
                  Timestamp arrival,
                  bool recovered);
  // A released gap outlived the RTX path (the reassembler's dead gap
  // watchdog): ask the peer for a key frame, one request per watchdog
  // window at most.
  void OnDeadGap(uint32_t sequence, Timestamp now);
  // The watchdog window: twice the smallest active round trip plus the
  // margin the config adds - a gap RTX can still fill is not a dead one.
  TimeDelta DeadGapWait(Timestamp now) const;

  void ControlTick();
  // Everything `Start` does except the repeating task.
  void BeginControl();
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

  // Picture loss requests of this endpoint's decoder: cumulative count and
  // the arrival times inside the health window, pruned when read.
  uint64_t pli_count_ = 0;
  std::deque<Timestamp> pli_times_;

  // Repair requests received from the peer (RTCP), cumulative: generic
  // NACKs and PLI/FIR key frame requests.
  uint64_t nack_received_ = 0;
  uint64_t pli_received_ = 0;

  // Dead gap watchdog state: when the next key frame rescue may go out,
  // and how many went out.
  Timestamp next_keyframe_request_at_ = Timestamp::MinusInfinity();
  uint64_t keyframe_requests_sent_ = 0;

  // Decode side health (OnRenderedFrames): samples of the app's cumulative
  // rendered counter against the reassembler's cumulative release counter,
  // pruned to the health window when read. `rendered_since_` guards
  // against an app that restarts its counter.
  struct DecodeHealthSample {
    int64_t time_ms;
    uint64_t released;
    uint64_t rendered;
  };
  std::deque<DecodeHealthSample> decode_health_;
  bool have_render_feed_ = false;
  uint64_t rendered_since_ = 0;

  // Encoder target with scheduler queue pushback.
  double queue_time_ewma_ms_ = 0;

  // Per window usage the control plane reports; baselines of the last
  // reported window, only touched on the queue by `CollectUsage`.
  UsageTracker usage_tracker_;

  mutable Mutex stats_mutex_;
  SessionStats stats_;
};

}  // namespace multipath
}  // namespace webrtc

#endif  // MODULES_MULTIPATH_PATH_SESSION_H_
