/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

// Plane addressing of the y4m writer and reader: row pointers into the
// I420 planes (the same escape the screen capture source takes for its
// plane math).
#pragma allow_unsafe_buffers

#include "nearo/demo/demo_endpoint.h"

#include <fstream>

#include "api/call/transport.h"
#include "api/environment/environment_factory.h"
#include "api/function_view.h"
#include "api/make_ref_counted.h"
#include "api/rtp_parameters.h"
#include "api/scoped_refptr.h"
#include "api/task_queue/default_task_queue_factory.h"
#include "api/task_queue/pending_task_safety_flag.h"
#include "test/time_controller/real_time_controller.h"
#include "api/video/builtin_video_bitrate_allocator_factory.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame_buffer.h"
#include "api/video/video_sink_interface.h"
#include "api/video/video_source_interface.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "call/call.h"
#include "rtc_base/event.h"
#include "call/video_receive_stream.h"
#include "call/video_send_stream.h"
#include "modules/multipath/lease_client.h"
#include "absl/strings/str_split.h"
#include "api/field_trials.h"
#include "api/make_ref_counted.h"
#include "modules/multipath/quality_policy.h"
#include "rtc_base/event.h"
#include "modules/rtp_rtcp/include/rtp_header_extension_map.h"
#include "rtc_base/logging.h"
#include "nearo/client/http_lease_server.h"
#include "json/json.h"
#include "nearo/transport/udp_path_link.h"
#include "third_party/libyuv/include/libyuv/scale.h"
#include "video/config/video_encoder_config.h"

namespace webrtc {
namespace nearo {
namespace {

// Runs `task` on `queue` and waits for it (rtc_base's SendTask is
// testonly; this is the same ten lines).
void SendTaskOnQueue(TaskQueueBase* task_queue, FunctionView<void()> task) {
  Event done;
  task_queue->PostTask([&done, task] {
    task();
    done.Set();
  });
  done.Wait(Event::kForever);
}


// Same wire identity the harness and its reports use.
constexpr uint32_t kMediaSsrc = 0x0A110001;
constexpr uint32_t kRtxSsrc = 0x0A110002;
constexpr int kMediaPayloadType = 96;
constexpr int kRtxPayloadType = 97;
constexpr uint32_t kControlledSessionId = 0x4E415241;
constexpr uint32_t kControllerSessionId = 0x4E415242;
constexpr const char* kCodec = "VP9";

// RTCP of the receiving call goes to its session through a one task hop:
// `MultipathSession::SendRtcp` pumps the session, which can re-enter the
// reassembler while a frame release is still walking its pending set
// (the same cycle the e2e harness breaks the same way).
class DeferredRtcpTransport : public Transport {
 public:
  DeferredRtcpTransport(TaskQueueBase* queue, multipath::MultipathSession* session)
      : queue_(queue), session_(session) {}

  DeferredRtcpTransport(const DeferredRtcpTransport&) = delete;
  DeferredRtcpTransport& operator=(const DeferredRtcpTransport&) = delete;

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

  void Stop() {
    stopped_ = true;
    alive_.reset();
  }

 private:
  TaskQueueBase* const queue_;
  multipath::MultipathSession* const session_;
  ScopedTaskSafety alive_;
  bool stopped_ = false;
};

// A y4m file (I420) read once and looped. The class pushes frames into
// the send stream at `fps`, at the resolution the quality policy asks
// for (`SetOutputResolution` scales with libyuv), exactly like the
// harness's screen capture source does for the encoder.
class Y4mSource : public VideoSourceInterface<VideoFrame> {
 public:
  explicit Y4mSource(int fps) : fps_(fps) {}

  // Reads `path`; false with the reason in `error`.
  bool Load(const std::string& path, std::string* error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
      *error = "cannot open " + path;
      return false;
    }
    std::string line;
    std::getline(file, line);
    if (line.rfind("YUV4MPEG2", 0) != 0) {
      *error = path + " is not y4m";
      return false;
    }
    // W= H= F= of the header.
    size_t w = 0;
    size_t h = 0;
    // The header tokens are W<h>, H<h>, F<fps>:<scale>.
    for (const auto& token : absl::StrSplit(line, ' ')) {
      if (!token.empty() && token[0] == 'W') {
        w = std::atoi(std::string(token.substr(1)).c_str());
      } else if (!token.empty() && token[0] == 'H') {
        h = std::atoi(std::string(token.substr(1)).c_str());
      }
    }
    if (w == 0 || h == 0) {
      *error = "y4m header has no W= H=";
      return false;
    }
    width_ = static_cast<int>(w);
    height_ = static_cast<int>(h);
    const size_t plane = width_ * height_;
    const size_t frame_size = plane + plane / 2;
    std::string magic(6, '\0');
    std::vector<uint8_t> data(frame_size);
    while (file.read(magic.data(), 6) && magic.rfind("FRAME", 0) == 0) {
      std::getline(file, line);  // End of the FRAME header line.
      file.read(reinterpret_cast<char*>(data.data()),
                static_cast<std::streamsize>(frame_size));
      if (file.gcount() !=
          static_cast<std::streamsize>(frame_size)) {
        break;
      }
      frames_.push_back(data);
    }
    if (frames_.empty()) {
      *error = "no frames in " + path;
      return false;
    }
    return true;
  }

  void AddOrUpdateSink(VideoSinkInterface<VideoFrame>* sink,
                       const VideoSinkWants& wants) override {
    sink_ = sink;
  }

  void RemoveSink(VideoSinkInterface<VideoFrame>* sink) override {
    if (sink_ == sink) {
      sink_ = nullptr;
    }
  }

  // What the quality policy asked for; the next frame lands at it.
  void SetOutputResolution(int width, int height) {
    out_width_ = width;
    out_height_ = height;
  }

  void SetFps(int fps) { fps_ = fps; }

  // The next frame of the loop, at the current output resolution.
  void EmitNext() {
    ++emit_calls_;
    if (sink_ == nullptr || frames_.empty()) {
      return;
    }
    ++emits_;
    const size_t plane = width_ * height_;
    const std::vector<uint8_t>& src = frames_[next_ % frames_.size()];
    ++next_;
    const int out_w = out_width_ > 0 ? out_width_ : width_;
    const int out_h = out_height_ > 0 ? out_height_ : height_;
    scoped_refptr<I420Buffer> buffer =
        I420Buffer::Create(out_w, out_h);
    if (out_w == width_ && out_h == height_) {
      std::memcpy(buffer->MutableDataY(), src.data(), plane);
      const uint8_t* u = src.data();
      // The unsafe-buffers plugin counts pointer arithmetic; index
      // copies through spans instead.
      std::vector<uint8_t> u_plane(src.begin() + static_cast<std::ptrdiff_t>(
                                               plane),
                                   src.begin() + static_cast<std::ptrdiff_t>(
                                                     plane + plane / 4));
      std::memcpy(buffer->MutableDataU(), u_plane.data(), plane / 4);
      std::vector<uint8_t> v_plane(
          src.begin() + static_cast<std::ptrdiff_t>(plane + plane / 4),
          src.end());
      std::memcpy(buffer->MutableDataV(), v_plane.data(), plane / 4);
      static_cast<void>(u);
    } else {
      // The y, u and v planes as three vectors: libyuv scales between
      // them without pointer arithmetic here.
      std::vector<uint8_t> y(src.begin(),
                             src.begin() + static_cast<std::ptrdiff_t>(plane));
      std::vector<uint8_t> u(src.begin() + static_cast<std::ptrdiff_t>(plane),
                             src.begin() +
                                 static_cast<std::ptrdiff_t>(plane +
                                                             plane / 4));
      std::vector<uint8_t> v(src.begin() +
                                 static_cast<std::ptrdiff_t>(plane +
                                                             plane / 4),
                             src.end());
      libyuv::I420Scale(y.data(), width_, u.data(), width_ / 2, v.data(),
                        width_ / 2, width_, height_, buffer->MutableDataY(),
                        buffer->StrideY(), buffer->MutableDataU(),
                        buffer->StrideU(), buffer->MutableDataV(),
                        buffer->StrideV(), out_w, out_h, libyuv::kFilterBox);
    }
    // The render time drives the frame's NTP stamp downstream, and
    // VideoStreamEncoder drops a frame whose NTP goes backwards against
    // whatever the first frame's stamp read there. A stream relative
    // stamp high above any real clock read keeps the sequence strictly
    // increasing without betting on which clock downstream reads.
    const int64_t render_ms =
        static_cast<int64_t>(1735500000000LL) +
        static_cast<int64_t>(frame_timestamp_us_ / 1000u);
    // The NTP stamp is set explicitly: the encoder compares it against
    // previous frames and drops anything that moves backwards, and the
    // render-time fallback path adds an internal offset that a stream
    // relative stamp cannot predict.
    VideoFrame frame = VideoFrame::Builder()
                           .set_video_frame_buffer(buffer)
                           .set_timestamp_ms(render_ms)
                           .set_ntp_time_ms(render_ms)
                           .set_timestamp_us(frame_timestamp_us_)
                           .build();
    frame_timestamp_us_ += 1000000u / static_cast<uint32_t>(std::max(1, fps_));
    sink_->OnFrame(frame);
  }

 private:
  int fps_;
  VideoSinkInterface<VideoFrame>* sink_ = nullptr;
  int width_ = 0;
  int height_ = 0;
  int out_width_ = 0;
  int out_height_ = 0;
  uint32_t frame_timestamp_us_ = 0;
  size_t next_ = 0;
  uint64_t emit_calls_ = 0;
  uint64_t emits_ = 0;

 public:
  uint64_t emit_calls() const { return emit_calls_; }
  uint64_t emits() const { return emits_; }

 private:
  std::vector<std::vector<uint8_t>> frames_;
};

// The receiver's display: counts what the decoder rendered, samples the
// per second display fps, and optionally writes the frames as y4m.
class StatsSink : public VideoSinkInterface<VideoFrame> {
 public:
  explicit StatsSink(Clock* clock) : clock_(clock) {}

  void EnableDump(const std::string& path, int fps) {
    dump_path_ = path;
    dump_fps_ = fps;
    dump_stream_.open(path, std::ios::binary);
  }

  void OnFrame(const VideoFrame& frame) override {
    const int64_t now = clock_->TimeInMilliseconds();
    MutexLock lock(&lock_);
    ++frames_;
    last_width_ = frame.width();
    last_height_ = frame.height();
    if (first_frame_ms_ < 0) {
      first_frame_ms_ = now;
    } else {
      // A display gap of more than 150 ms is a stall: the report keeps
      // the list so the judge script can see whether the pipeline, not
      // the policy, ate the framerate.
      const int64_t gap = now - last_frame_ms_;
      if (gap > 150) {
        stalls_.emplace_back(now - first_frame_ms_, gap);
      }
    }
    last_frame_ms_ = now;
    if (now - second_start_ms_ >= 1000) {
      const double fps = (frames_ - second_frames_) * 1000.0 /
                         std::max<int64_t>(1, now - second_start_ms_);
      fps_per_second_.push_back(fps);
      second_start_ms_ = now;
      second_frames_ = frames_;
    }
    if (dump_stream_.is_open()) {
      ++since_dump_;
      if (since_dump_ * dump_fps_ >= frames_) {
        since_dump_ = 0;
        Dump(frame);
      }
    }
  }

  void StartDumpHeader(int width, int height, int fps) {
    if (dump_stream_.is_open()) {
      dump_stream_ << "YUV4MPEG2 W" << width << " H" << height << " F"
                   << fps << ":1 Ip A1:1 C420jpeg\n";
      dump_width_ = width;
      dump_height_ = height;
    }
  }

  uint64_t frames() const {
    MutexLock lock(&lock_);
    return frames_;
  }
  std::vector<double> fps_per_second() const {
    MutexLock lock(&lock_);
    return fps_per_second_;
  }
  // Display stalls (gaps above 150 ms): <time since the first frame, gap>.
  std::vector<std::pair<int64_t, int64_t>> stalls() const {
    MutexLock lock(&lock_);
    return stalls_;
  }
  int width() const {
    MutexLock lock(&lock_);
    return last_width_;
  }
  int height() const {
    MutexLock lock(&lock_);
    return last_height_;
  }

 private:
  void Dump(const VideoFrame& frame) {
    scoped_refptr<I420BufferInterface> i420 =
        frame.video_frame_buffer()->ToI420();
    if (i420 == nullptr) {
      return;
    }
    if (i420->width() != dump_width_ || i420->height() != dump_height_) {
      // Re-head the file at a resolution switch: readers see a fresh
      // stream.
      StartDumpHeader(i420->width(), i420->height(), dump_fps_);
    }
    dump_stream_ << "FRAME\n";
    const int w = i420->width();
    const int h = i420->height();
    for (int r = 0; r < h; ++r) {
      dump_stream_.write(
          reinterpret_cast<const char*>(i420->DataY() + r * i420->StrideY()),
          w);
    }
    for (int r = 0; r < h / 2; ++r) {
      dump_stream_.write(
          reinterpret_cast<const char*>(i420->DataU() + r * i420->StrideU()),
          w / 2);
    }
    for (int r = 0; r < h / 2; ++r) {
      dump_stream_.write(
          reinterpret_cast<const char*>(i420->DataV() + r * i420->StrideV()),
          w / 2);
    }
  }

  Clock* const clock_;
  mutable Mutex lock_;
  uint64_t frames_ RTC_GUARDED_BY(&lock_) = 0;
  uint64_t second_frames_ RTC_GUARDED_BY(&lock_) = 0;
  int64_t second_start_ms_ RTC_GUARDED_BY(&lock_) = 0;
  int last_width_ RTC_GUARDED_BY(&lock_) = 0;
  int last_height_ RTC_GUARDED_BY(&lock_) = 0;
  int64_t first_frame_ms_ RTC_GUARDED_BY(&lock_) = -1;
  int64_t last_frame_ms_ RTC_GUARDED_BY(&lock_) = -1;
  std::vector<std::pair<int64_t, int64_t>> stalls_ RTC_GUARDED_BY(&lock_);
  std::vector<double> fps_per_second_ RTC_GUARDED_BY(&lock_);
  std::string dump_path_;
  std::ofstream dump_stream_;
  int dump_fps_ = 10;
  int dump_width_ = 0;
  int dump_height_ = 0;
  uint64_t since_dump_ = 0;
};

}  // namespace

namespace {
int64_t RunNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}  // namespace

namespace {

// Log lines go to the file as they are produced: a demo run that gets
// killed hard still leaves its estimate traces behind. A few lines a
// second make the per line flush cost a rounding error.
class FileLogSink : public webrtc::LogSink {
 public:
  explicit FileLogSink(const std::string& path) : stream_(path, std::ios::app) {}
  ~FileLogSink() override { stream_.close(); }
  FileLogSink(const FileLogSink&) = delete;
  FileLogSink& operator=(const FileLogSink&) = delete;

  bool good() const { return stream_.good(); }
  void OnLogMessage(const std::string& message) override {
    stream_ << message << "\n";
    stream_.flush();
  }

 private:
  std::ofstream stream_;
};

}  // namespace

bool ApplyDemoLogOptions(const std::string& level_name,
                         const std::string& file_path,
                         std::string* error) {
  // "off" keeps the build default (warnings on stderr). The environment
  // reads NEARO_TRACE=1 as "verbose": same switch the previous demo used,
  // without the side effects it had.
  std::string name = level_name;
  const char* trace = ::getenv("NEARO_TRACE");
  if (trace != nullptr && std::string(trace) == "1" &&
      (name.empty() || name == "off")) {
    name = "verbose";
  }
  webrtc::LoggingSeverity severity = webrtc::LS_WARNING;
  if (name == "info") {
    severity = webrtc::LS_INFO;
  } else if (name == "verbose") {
    severity = webrtc::LS_VERBOSE;
  } else if (!name.empty() && name != "off") {
    *error = "--log must be off, info or verbose, not '" + name + "'";
    return false;
  }
  webrtc::LogMessage::LogToDebug(severity);
  webrtc::LogMessage::LogTimestamps();
  static FileLogSink* file_sink = nullptr;
  if (!file_path.empty()) {
    file_sink = new FileLogSink(file_path);
    if (!file_sink->good()) {
      *error = "cannot open log file '" + file_path + "'";
      delete file_sink;
      file_sink = nullptr;
      return false;
    }
    // Warnings and up stay on stderr as well: the operator's live view.
    webrtc::LogMessage::AddLogToStream(file_sink, severity);
  }
  return true;
}

bool RunDemoEndpoint(const DemoEndpointConfig& config,
                     std::string* report_json,
                     std::string* error) {
  const bool sender = config.role == "sender";
  // Real time: the environment's defaults are the system clock and the
  // default task queue factory.
  FieldTrials field_trials("WebRTC-BweWindowSizeInPackets/Enabled-15/");
  EnvironmentFactory env_factory;
  env_factory.Set(&field_trials);
  Environment env = env_factory.Create();
  auto queue = env.task_queue_factory().CreateTaskQueue(
      "nearo-demo", TaskQueueFactory::Priority::kNormal);

  // The relay paths: real UDP sockets on this side, aimed at the relay.
  UdpPathNetwork::Config network_config;
  network_config.queue = queue.get();
  network_config.bind_ip = config.local_ip;
  network_config.remote_ip = config.remote_ip;
  UdpPathNetwork network(network_config);

  RtpHeaderExtensionMap rtp_extensions;
  rtp_extensions.RegisterByUri(3, RtpExtension::kAbsSendTimeUri);
  rtp_extensions.RegisterByUri(4, RtpExtension::kVideoRotationUri);
  rtp_extensions.RegisterByUri(5, RtpExtension::kDependencyDescriptorUri);

  // The sessions. The sender sends media; the receiver receives it.
  multipath::MultipathSessionConfig session_config;
  session_config.name = config.role;
  session_config.session_id =
      sender ? kControlledSessionId : kControllerSessionId;
  session_config.clock = &env.clock();
  session_config.queue = queue.get();
  session_config.field_trials = &env.field_trials();
  session_config.rtp_extensions = &rtp_extensions;
  // The receive stream does not exist yet; the dead gap rescue reads this
  // pointer on the session queue, which is also where it gets set.
  VideoReceiveStreamInterface* recv_stream = nullptr;
  if (sender) {
    session_config.send_media_ssrc = kMediaSsrc;
    session_config.send_media_payload_type = kMediaPayloadType;
    session_config.send_rtx_payload_type = kRtxPayloadType;
    session_config.scheduler.media_ssrc = kMediaSsrc;
    session_config.scheduler.media_payload_type = kMediaPayloadType;
    session_config.scheduler.rtx_payload_type = kRtxPayloadType;
    session_config.controller.quality.start_fps = config.fps;
  } else {
    session_config.receive_media_ssrc = kMediaSsrc;
    session_config.receive_media_payload_type = kMediaPayloadType;
    // Dead gap rescue: a released gap the RTX path never filled asks the
    // sender for a key frame (rate limited inside the session). The PLI
    // this produces goes out through the deferred RTCP transport below.
    session_config.request_key_frame = [&recv_stream]() {
      if (recv_stream != nullptr) {
        recv_stream->GenerateKeyFrame();
      }
    };
  }
  session_config.link = network.link();
  auto session =
      std::make_unique<multipath::MultipathSession>(session_config);

  // The lease client and the pool. Endpoints are "ip:port" of the relay;
  // the binder maps each onto a UDP socket.
  multipath::LeaseClientConfig lease_config;
  lease_config.client_session_uuid = config.session_id;
  lease_config.role = sender ? multipath::LeaseEndpointRole::kControlled
                             : multipath::LeaseEndpointRole::kController;
  lease_config.want_paths = config.want_paths;
  lease_config.usage_interval_ms = 5000;
  lease_config.request_retry_base_ms = 200;
  lease_config.renew_retry_base_ms = 200;
  HttpLeaseServer lease_server(config.server_host, config.server_port,
                               config.token);
  // The pool's binder maps the lease's "ip:port" endpoints onto UDP
  // sockets of this side, one local port per path from the block the
  // two processes were given (they must not share it, or the relay
  // learns one address per port).
  int bound_paths = 0;
  multipath::PathPool pool(
      multipath::PathPool::Config{
          [&network, &config, &bound_paths](const multipath::LeasedPath& path) {
            const size_t colon = path.endpoint.rfind(':');
            if (colon == std::string::npos) {
              return false;
            }
            // The lease names the relay's real address; when this side's
            // --remote_ip names a link shaper in front of the relay (the
            // demo's shaping), the datagrams aim there instead, same
            // port. The shaper forwards to the relay.
            const std::string host =
                config.remote_ip.empty()
                    ? path.endpoint.substr(0, colon)
                    : config.remote_ip;
            const int port = std::atoi(path.endpoint.substr(colon + 1).c_str());
            const int local_port =
                config.local_port_base + 2 * bound_paths++;
            return network.AddPath(path.path_id, host,
                                   static_cast<uint16_t>(port),
                                   static_cast<uint16_t>(local_port));
          }},
      session.get());
  auto lease_client = std::make_unique<multipath::LeaseClient>(
      lease_config, &lease_server, &pool);

  // The one call this side needs: the sender's call is told its bitrate
  // by the session's network controller; the factory has to be in the
  // config before the call is created. The receiver's plain call runs
  // the decode side.
  std::unique_ptr<Call> call;
  {
    CallConfig call_config(env, queue.get());
    call_config.bitrate_config.start_bitrate_bps = 300000;
    call_config.bitrate_config.min_bitrate_bps = 30000;
    if (sender) {
      call_config.network_controller_factory =
          session->network_controller_factory();
    }
    SendTaskOnQueue(queue.get(), [&] {
      session->Start();
      // The call is born on its queue, the way the harness builds it.
      call = Call::Create(std::move(call_config));
    });
  }
  SendTaskOnQueue(queue.get(), [&] {
    session->set_call(call.get());
    // This side receives the peer's feedback: NACKs drive RTX, PLIs ask
    // for key frames. Without a receiver here the session drops every
    // RTCP packet and lossy paths stall the video.
    session->set_receiver(call->Receiver());
    call->SignalChannelNetworkState(MediaType::VIDEO, kNetworkUp);
    // The UDP wire starts here: without `Start` the path sockets accept
    // nothing and every send comes back "path down".
    network.SetSession(session.get());
    network.Start();
  });

  // Pipeline. The y4m input of the sender, the stats display of the
  // receiver.
  auto encoder_factory = CreateBuiltinVideoEncoderFactory();
  auto decoder_factory = CreateBuiltinVideoDecoderFactory();
  auto allocator_factory = CreateBuiltinVideoBitrateAllocatorFactory();

  std::unique_ptr<Y4mSource> source;
  std::unique_ptr<StatsSink> display;
  std::unique_ptr<DeferredRtcpTransport> rtcp_transport;
  VideoSendStream* send_stream = nullptr;
  RepeatingTaskHandle capture_task_;
  int applied_width = 1280;
  int applied_height = 720;
  int applied_fps = config.fps;
  bool decode_ok = false;
  std::string load_error;

  SendTaskOnQueue(queue.get(), [&] {
    lease_client->Start(env.clock().CurrentTime());
    if (sender) {
      source = std::make_unique<Y4mSource>(config.fps);
      if (!source->Load(config.y4m_path, &load_error)) {
        return;
      }
      source->SetOutputResolution(applied_width, applied_height);
      VideoSendStream::Config send_config(session.get());
      send_config.encoder_settings.encoder_factory = encoder_factory.get();
      send_config.encoder_settings.bitrate_allocator_factory =
          allocator_factory.get();
      send_config.rtp.ssrcs.push_back(kMediaSsrc);
      send_config.rtp.payload_name = kCodec;
      send_config.rtp.payload_type = kMediaPayloadType;
      send_config.rtp.rtx.ssrcs.push_back(kRtxSsrc);
      send_config.rtp.rtx.payload_type = kRtxPayloadType;
      send_config.rtp.nack.rtp_history_ms = 1000;
      std::vector<RtpExtension> extensions = {
          RtpExtension(RtpExtension::kAbsSendTimeUri, 3),
          RtpExtension(RtpExtension::kVideoRotationUri, 4),
          RtpExtension(RtpExtension::kDependencyDescriptorUri, 5)};
      send_config.rtp.extensions = extensions;

      VideoEncoderConfig encoder_config;
      encoder_config.codec_type = PayloadStringToCodecType(kCodec);
      encoder_config.video_format = SdpVideoFormat(kCodec);
      encoder_config.content_type =
          VideoEncoderConfig::ContentType::kRealtimeVideo;
      encoder_config.frame_drop_enabled = true;
      encoder_config.max_bitrate_bps = multipath::kMax4kPeakBitrateKbps * 1000;
      encoder_config.number_of_streams = 1;
      encoder_config.is_quality_scaling_allowed = false;
      VideoStream stream;
      stream.max_framerate = config.fps;
      stream.min_bitrate_bps = 30000;
      stream.target_bitrate_bps = 2000000;
      stream.max_bitrate_bps = multipath::kMax4kPeakBitrateKbps * 1000;
      stream.scale_resolution_down_by = 1.0;
      stream.num_temporal_layers = 1;
      stream.scalability_mode = ScalabilityMode::kL1T1;
      stream.active = true;
      encoder_config.simulcast_layers.push_back(stream);
      // VP9 needs its settings spelled out (the encoder stream factory
      // dereferences them).
      VideoCodecVP9 vp9 = VideoEncoder::GetDefaultVp9Settings();
      vp9.automaticResizeOn = false;
      encoder_config.encoder_specific_settings =
          make_ref_counted<VideoEncoderConfig::Vp9EncoderSpecificSettings>(
              vp9);

      send_stream = call->CreateVideoSendStream(
          std::move(send_config), std::move(encoder_config));
      send_stream->SetSource(source.get(),
                             DegradationPreference::MAINTAIN_FRAMERATE_AND_RESOLUTION);
    } else {
      display = std::make_unique<StatsSink>(&env.clock());
      if (!config.dump_path.empty()) {
        display->EnableDump(config.dump_path, config.dump_fps);
      }
      rtcp_transport = std::make_unique<DeferredRtcpTransport>(
          queue.get(), session.get());
      VideoReceiveStreamInterface::Config recv_config(
          rtcp_transport.get(), decoder_factory.get());
      recv_config.decoders.push_back(VideoReceiveStreamInterface::Decoder(
          SdpVideoFormat(kCodec), kMediaPayloadType));
      recv_config.rtp.remote_ssrc = kMediaSsrc;
      recv_config.rtp.rtx_ssrc = kRtxSsrc;
      recv_config.rtp.rtx_associated_payload_types[kRtxPayloadType] =
          kMediaPayloadType;
      recv_config.rtp.nack.rtp_history_ms = 1000;
      recv_config.renderer = display.get();
      recv_config.enable_prerenderer_smoothing = false;
      recv_stream =
          call->CreateVideoReceiveStream(std::move(recv_config));
      recv_stream->Start();
      decode_ok = true;
    }
  });
  if (sender && !load_error.empty()) {
    *error = load_error;
    SendTaskOnQueue(queue.get(), [&] { session->Stop(); });
    return false;
  }
  if (sender) {
    SendTaskOnQueue(queue.get(), [&] {
      send_stream->Start();
      // The capture loop: a frame every 1000/fps ms, scaled to the
      // resolution the quality policy asked for.
      Y4mSource* source_ptr = source.get();
      int* fps_ptr = &applied_fps;
      capture_task_ = RepeatingTaskHandle::Start(
          queue.get(),
          [source_ptr, fps_ptr] {
            if (source_ptr != nullptr) {
              source_ptr->EmitNext();
            }
            return TimeDelta::Millis(std::max(1, 1000 / *fps_ptr));
          });
    });
  }

  // The loop: wall clock, stats once a second, the lease client and the
  // session's periodic work twice a second.
  uint64_t last_frames_encoded = 0;
  uint64_t last_emit_calls = 0;
  uint64_t last_emits = 0;
  VideoSendStream::Stats last_send_stats;
  const int64_t start_ms = RunNowMs();
  const int64_t end_ms = start_ms + config.duration_ms;
  std::vector<std::string> per_second;
  std::vector<multipath::SessionStats> last_stats;
  int64_t last_tick_ms = 0;
  // Evidence timelines. The sender samples the policy and the scheduler
  // every 100 ms (paths every 500 ms), the receiver its display every
  // 1 s: the judge script reads them instead of the per second stdout
  // lines, whose windows close only when a frame arrives. Every sample
  // carries the wall clock it was taken at, so the judge can close the
  // window where both endpoints were still alive - the receiver leaves
  // about a second before the sender does, and the sender's last second
  // of samples (its feedback gone, every path evicted, usable at 0) is
  // teardown noise no verdict should read.
  Json::Value sender_timeline(Json::arrayValue);
  Json::Value path_timeline(Json::arrayValue);
  Json::Value receiver_timeline(Json::arrayValue);
  int64_t timeline_base_ms = -1;
  int64_t last_path_sample_ms = -1;
  int64_t last_receiver_sample_ms = -1;
  multipath::SchedulerStats last_scheduler;
  int64_t last_scheduler_ms = -1;
  while (RunNowMs() < end_ms) {
    ::usleep(100 * 1000);
    SendTaskOnQueue(queue.get(), [&] {
      const Timestamp now = env.clock().CurrentTime();
      if (now.ms() - last_tick_ms >= 500) {
        lease_client->Tick(now);
        pool.Tick(now);
        last_tick_ms = now.ms();
      }
      if (sender) {
        const multipath::SessionStats stats = session->GetStats();
        if (send_stream != nullptr) {
          last_send_stats = send_stream->GetStats();
          last_frames_encoded = last_send_stats.frames_encoded;
        }
        // Apply the quality policy's decision to the capture and the
        // encoder. An fps move only re-rates the capture loop (the
        // encoder's max framerate is not reconfigured); a resolution move
        // is taken by the next scaled frame, whose new size restarts the
        // encoder - that cost is why the policy holds a rung before
        // giving it up.
        const int width = ResolutionWidth(stats.quality.resolution);
        const int height = ResolutionHeight(stats.quality.resolution);
        const int fps = stats.quality.fps;
        if (width != applied_width || height != applied_height ||
            fps != applied_fps) {
          const bool fps_changed = fps != applied_fps;
          applied_width = width;
          applied_height = height;
          applied_fps = fps;
          source->SetOutputResolution(width, height);
          if (fps_changed) {
            source->SetFps(fps);
          }
        }
        // The 100 ms policy/scheduler trace.
        if (timeline_base_ms < 0) {
          timeline_base_ms = now.ms();
          last_scheduler = stats.scheduler;
          last_scheduler_ms = now.ms();
        }
        {
          Json::Value item(Json::objectValue);
          item["t_ms"] = Json::Int64(now.ms() - timeline_base_ms);
          item["wall_ms"] = Json::Int64(RunNowMs());
          item["resolution"] = ResolutionName(stats.quality.resolution);
          item["policy_fps"] = stats.quality.fps;
          item["policy_usable_kbps"] = stats.quality.usable_bandwidth_kbps;
          item["policy_budget_kbps"] = stats.policy_budget_kbps;
          item["policy_overhead_kbps"] = stats.policy_overhead_kbps;
          item["encoder_target_kbps"] = stats.encoder_target_kbps;
          item["media_rate_cap_kbps"] = stats.media_rate_cap_kbps;
          item["aggregate_rate_kbps"] = stats.aggregate_rate_kbps;
          item["active_paths"] = Json::UInt64(stats.active_count);
          item["frames_encoded"] = Json::UInt64(last_frames_encoded);
          item["picture_loss_requests"] = Json::UInt64(stats.pli_received);
          // Where the display rate is lost before the wire: the capture
          // and encode rates, the frames the encoder queue shed, the
          // scheduler's queue depth and its stale frame drops.
          item["input_fps"] = last_send_stats.input_frame_rate;
          item["encode_fps"] = last_send_stats.encode_frame_rate;
          item["dropped_encoder_queue"] =
              Json::UInt64(last_send_stats.frames_dropped_by_encoder_queue);
          item["queue_time_ms"] =
              Json::Int64(stats.scheduler.queue_time_ms);
          item["stale_frames_dropped"] =
              Json::UInt64(stats.scheduler.stale_frames_dropped);
          item["parity_short_groups"] =
              Json::UInt64(stats.scheduler.parity_short_groups);
          // Scheduler rate counters over the window since the previous
          // sample, in kbps.
          const int64_t dt_ms =
              std::max<int64_t>(1, now.ms() - last_scheduler_ms);
          auto kbps_of = [dt_ms](uint64_t now_bytes, uint64_t before_bytes) {
            const int64_t delta = static_cast<int64_t>(now_bytes) -
                                  static_cast<int64_t>(before_bytes);
            return delta > 0
                       ? static_cast<Json::Int64>(delta * 8 / dt_ms)
                       : Json::Int64(0);
          };
          item["media_kbps_1s"] = kbps_of(stats.scheduler.media_bytes,
                                          last_scheduler.media_bytes);
          item["parity_kbps_1s"] = kbps_of(stats.scheduler.parity_bytes,
                                           last_scheduler.parity_bytes);
          item["rtx_kbps_1s"] = kbps_of(stats.scheduler.rtx_bytes,
                                        last_scheduler.rtx_bytes);
          item["padding_kbps_1s"] = kbps_of(stats.scheduler.padding_bytes,
                                            last_scheduler.padding_bytes);
          sender_timeline.append(item);
          last_scheduler = stats.scheduler;
          last_scheduler_ms = now.ms();
        }
        // The 500 ms per path trace: the estimate, the shaping rate and
        // the queue delay of every path, for the estimate side of the
        // story.
        if (last_path_sample_ms < 0 ||
            now.ms() - last_path_sample_ms >= 500) {
          last_path_sample_ms = now.ms();
          for (const auto& path : stats.paths) {
            Json::Value item(Json::objectValue);
            item["t_ms"] = Json::Int64(now.ms() - timeline_base_ms);
            item["path_id"] = path.id;
            item["active"] = path.active;
            item["bandwidth_kbps"] = path.bandwidth_kbps;
            item["rate_kbps"] = path.rate_kbps;
            item["queue_delay_ms"] = path.queue_delay_ms;
            item["bottleneck_group"] = path.bottleneck_group;
            item["probing"] = path.probing;
            path_timeline.append(item);
          }
        }
      } else if (recv_stream != nullptr) {
        const VideoReceiveStreamInterface::Stats recv =
            recv_stream->GetStats();
        session->OnRenderedFrames(recv.frames_rendered, now);
        if (display != nullptr && display->frames() > 0 && !decode_ok) {
          decode_ok = true;
        }
        // The 1 s display trace: the window the display fps is judged
        // over, from cumulative counters, not from arrival paced windows.
        if (last_receiver_sample_ms < 0 ||
            now.ms() - last_receiver_sample_ms >= 1000) {
          if (last_receiver_sample_ms < 0) {
            timeline_base_ms = now.ms();
          }
          last_receiver_sample_ms = now.ms();
          Json::Value item(Json::objectValue);
          item["t_ms"] = Json::Int64(now.ms() - timeline_base_ms);
          item["wall_ms"] = Json::Int64(RunNowMs());
          item["frames_displayed"] =
              Json::UInt64(display != nullptr ? display->frames() : 0);
          item["frames_decoded"] = Json::UInt64(recv.frames_decoded);
          item["frames_dropped"] = Json::UInt64(recv.frames_dropped);
          // Where the display rate is lost at this end: the frame buffer's
          // network and decode rates, the decode cost and the jitter
          // buffer depth.
          item["decode_fps"] = recv.decode_frame_rate;
          item["network_fps"] = recv.network_frame_rate;
          item["decode_ms"] = recv.decode_ms;
          item["jitter_buffer_ms"] = recv.jitter_buffer_ms;
          receiver_timeline.append(item);
        }
      }
    });
    if (config.stats_interval_ms > 0 &&
        RunNowMs() - start_ms >=
            static_cast<int64_t>(per_second.size()) *
                config.stats_interval_ms) {
      // One stdout line a second, the operator's live view.
      SendTaskOnQueue(queue.get(), [&] {
        multipath::SessionStats stats = session->GetStats();
        std::string line = std::string("t=") +
                           std::to_string((RunNowMs() - start_ms) / 1000) + "s ";
        if (sender) {
          line += std::string("res ") +
                  ResolutionName(stats.quality.resolution) + " fps " +
                  std::to_string(stats.quality.fps) + " usable " +
                  std::to_string(stats.quality.usable_bandwidth_kbps) +
                  " budget " + std::to_string(stats.policy_budget_kbps) +
                  " ovh " + std::to_string(stats.policy_overhead_kbps) +
                  " kbps, paths " + std::to_string(stats.active_count) + "/" +
                  std::to_string(stats.paths.size());
          uint64_t tx = 0;
          for (const auto& wire : stats.wire) {
            tx += wire.tx_bytes;
          }
          line += ", tx " + std::to_string(tx / 1024) + " KiB";
        } else if (display != nullptr) {
          line += "fps " + std::to_string(display->fps_per_second().empty()
                                              ? 0.0
                                              : display->fps_per_second().back()) +
                  ", frames " + std::to_string(display->frames());
          std::vector<int> rtts;
          for (const auto& path : stats.paths) {
            if (path.active && path.rtt_ms > 0) {
              rtts.push_back(path.rtt_ms);
            }
          }
          if (!rtts.empty()) {
            line += ", rtt " + std::to_string(rtts.front()) + "-" +
                    std::to_string(rtts.back()) + " ms";
          }
        }
        per_second.push_back(line);
      });
      if (!per_second.empty()) {
        std::printf("%s\n", per_second.back().c_str());
        std::fflush(stdout);
      }
    }
  }

  // Teardown and the report.
  uint64_t frames_displayed = 0;
  VideoReceiveStreamInterface::Stats last_recv_stats;
  bool had_lease_flag = false;
  SendTaskOnQueue(queue.get(), [&] {
    const Timestamp now = env.clock().CurrentTime();
    if (!sender && recv_stream != nullptr) {
      last_recv_stats = recv_stream->GetStats();
    }
    had_lease_flag = !lease_client->lease_id().empty();
    if (source != nullptr) {
      last_emit_calls = source->emit_calls();
      last_emits = source->emits();
    }
    lease_client->Stop(now);
    last_stats.push_back(session->GetStats());
    if (sender) {
      capture_task_.Stop();
      send_stream->Stop();
      call->DestroyVideoSendStream(send_stream);
      send_stream = nullptr;
    } else {
      recv_stream->Stop();
      call->DestroyVideoReceiveStream(recv_stream);
      recv_stream = nullptr;
      rtcp_transport->Stop();
      rtcp_transport.reset();
    }
    // The call owns the transport controller, whose periodic task works
    // the session's network controller from its own thread: the call
    // goes before the session stops.
    call.reset();
    session->Stop();
  });

  const multipath::SessionStats& stats = last_stats.front();
  Json::Value report(Json::objectValue);
  report["role"] = config.role;
  report["session_id"] = config.session_id;
  report["duration_ms"] = Json::Int64(config.duration_ms);
  report["has_lease"] = had_lease_flag;
  if (sender) {
    report["resolution"] = ResolutionName(stats.quality.resolution);
    report["policy_fps"] = stats.quality.fps;
    report["usable_kbps"] = stats.quality.usable_bandwidth_kbps;
    report["frames_encoded"] = Json::UInt64(last_frames_encoded);
    // Encoder queue drops over the run, from the send stream's stats: a
    // share past ~3% says the run measured the machine, not the product
    // (the judge reads it as INVALID, not as FAIL).
    report["input_frames"] = Json::UInt64(last_send_stats.frames);
    report["frames_dropped_by_encoder_queue"] =
        Json::UInt64(last_send_stats.frames_dropped_by_encoder_queue);
    report["media_ready"] = stats.media_ready;
    report["emit_calls"] = Json::UInt64(last_emit_calls);
    report["emits"] = Json::UInt64(last_emits);
    Json::Value rungs(Json::arrayValue);
    for (const multipath::FpsChange& change : stats.fps_changes) {
      Json::Value item(Json::objectValue);
      item["at_ms"] = Json::Int64(change.at.ms());
      // t_ms is relative to the session's first timeline sample; the raw
      // clock value stays in at_ms.
      item["t_ms"] = Json::Int64(timeline_base_ms < 0
                                     ? 0
                                     : change.at.ms() - timeline_base_ms);
      item["from"] = change.from;
      item["to"] = change.to;
      item["usable_kbps"] = change.usable_kbps;
      item["budget_kbps"] = change.budget_kbps;
      item["need_kbps"] = change.need_kbps;
      item["overhead_kbps"] = change.overhead_kbps;
      item["reason"] = multipath::FpsChangeReasonName(change.reason);
      item["delivered_fps"] = change.delivered_fps;
      rungs.append(item);
    }
    report["fps_changes"] = rungs;
    // Every resolution rung the ladder gave up or took, straight from the
    // policy's own record: the budget, the usable rate it read, the
    // delivered frame rate it read (kCarried moves) and the reason. A
    // downgrade leaves nothing on the wire to explain itself, so the
    // reason rides with the record.
    Json::Value quality_rungs(Json::arrayValue);
    for (const multipath::QualityChange& change : stats.quality_changes) {
      Json::Value item(Json::objectValue);
      item["at_ms"] = Json::Int64(change.at.ms());
      item["t_ms"] = Json::Int64(timeline_base_ms < 0
                                     ? 0
                                     : change.at.ms() - timeline_base_ms);
      item["from"] = ResolutionName(change.from);
      item["to"] = ResolutionName(change.to);
      item["usable_kbps"] = change.usable_kbps;
      item["budget_kbps"] = change.budget_kbps;
      item["reason"] = multipath::QualityChangeReasonName(change.reason);
      item["delivered_fps"] = change.delivered_fps;
      quality_rungs.append(item);
    }
    report["resolution_changes"] = quality_rungs;
    // What the estimator did to itself (see `EstimateCounters`): the
    // attribution side of every usable dip.
    Json::Value counters(Json::objectValue);
    counters["probe_burst_exemptions"] = Json::UInt64(
        stats.estimate_counters.probe_burst_exemptions);
    counters["demand_cap_waits"] =
        Json::UInt64(stats.estimate_counters.demand_cap_waits);
    counters["backoffs_hard"] =
        Json::UInt64(stats.estimate_counters.backoffs_hard);
    counters["backoffs_soft"] =
        Json::UInt64(stats.estimate_counters.backoffs_soft);
    counters["cap_writes_saturated"] = Json::UInt64(
        stats.estimate_counters.cap_writes_saturated);
    counters["cap_writes_delivery"] = Json::UInt64(
        stats.estimate_counters.cap_writes_delivery);
    counters["cap_keeps_quiet_merge"] = Json::UInt64(
        stats.estimate_counters.cap_keeps_quiet_merge);
    counters["group_probes_carried"] = Json::UInt64(
        stats.estimate_counters.group_probes_carried);
    counters["group_probes_failed"] = Json::UInt64(
        stats.estimate_counters.group_probes_failed);
    counters["group_probes_unissued"] = Json::UInt64(
        stats.estimate_counters.group_probes_unissued);
    counters["dissolves"] = Json::UInt64(stats.estimate_counters.dissolves);
    counters["demotions"] = Json::UInt64(stats.estimate_counters.demotions);
    counters["readmissions"] =
        Json::UInt64(stats.estimate_counters.readmissions);
    counters["blackout_holds"] =
        Json::UInt64(stats.estimate_counters.blackout_holds);
    report["estimate_counters"] = counters;
    report["timeline"] = sender_timeline;
    report["path_timeline"] = path_timeline;
  } else {
    frames_displayed = display->frames();
    report["frames_displayed"] = Json::UInt64(frames_displayed);
    report["display_width"] = display->width();
    report["display_height"] = display->height();
    Json::Value fps_values(Json::arrayValue);
    double sum = 0;
    for (double fps : display->fps_per_second()) {
      fps_values.append(fps);
      sum += fps;
    }
    report["fps_per_second"] = fps_values;
    report["fps_mean"] = fps_values.empty()
                             ? 0.0
                             : sum / static_cast<double>(fps_values.size());
    report["frames_decoded"] = Json::UInt64(last_recv_stats.frames_decoded);
    report["frames_dropped"] = Json::UInt64(last_recv_stats.frames_dropped);
    report["freeze_count"] = last_recv_stats.freeze_count;
    report["jitter_buffer_ms"] = last_recv_stats.jitter_buffer_ms;
    report["frames_timeline"] = receiver_timeline;
    Json::Value stall_values(Json::arrayValue);
    for (const auto& [at_ms, gap_ms] : display->stalls()) {
      Json::Value item(Json::objectValue);
      item["t_ms"] = Json::Int64(at_ms);
      item["gap_ms"] = Json::Int64(gap_ms);
      stall_values.append(item);
    }
    report["stalls"] = stall_values;
  }

  // Per path: what this endpoint sent or received, the measured RTT, and
  // (receiver) each path's share of the received bytes.
  uint64_t total_bytes = 0;
  std::vector<std::pair<std::string, uint64_t>> path_bytes;
  for (const auto& wire : stats.wire) {
    const uint64_t bytes = sender ? wire.tx_bytes : wire.rx_bytes;
    total_bytes += bytes;
    path_bytes.emplace_back(wire.id, bytes);
  }
  Json::Value paths(Json::arrayValue);
  for (const auto& [id, bytes] : path_bytes) {
    Json::Value item(Json::objectValue);
    item["path_id"] = id;
    item["bytes"] = Json::UInt64(bytes);
    if (total_bytes > 0) {
      item["contribution_pct"] =
          100.0 * static_cast<double>(bytes) /
          static_cast<double>(total_bytes);
    }
    for (const auto& path : stats.paths) {
      if (path.id == id) {
        item["active"] = path.active;
        item["rtt_ms"] = path.rtt_ms;
        item["loss_ratio"] = path.loss_ratio;
        if (sender) {
          item["bandwidth_kbps"] = path.bandwidth_kbps;
        }
      }
    }
    for (const auto& wire : stats.wire) {
      if (wire.id == id) {
        item["tx_bytes"] = Json::UInt64(wire.tx_bytes);
        item["rx_bytes"] = Json::UInt64(wire.rx_bytes);
        item["lost_packets"] = Json::UInt64(wire.lost_packets);
        item["expected_packets"] = Json::UInt64(wire.expected_packets);
      }
    }
    paths.append(item);
  }
  report["paths"] = paths;

  Json::StreamWriterBuilder builder;
  builder["indentation"] = "";
  *report_json = Json::writeString(builder, report);
  if (!config.report_path.empty()) {
    std::ofstream out(config.report_path);
    out << *report_json;
  }
  SendTaskOnQueue(queue.get(), [&] {
    session.reset();
    lease_client.reset();
  });
  return true;
}

}  // namespace nearo
}  // namespace webrtc
