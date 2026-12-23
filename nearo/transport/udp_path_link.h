/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_TRANSPORT_UDP_PATH_LINK_H_
#define NEARO_TRANSPORT_UDP_PATH_LINK_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <thread>
#include <vector>

#include "api/scoped_refptr.h"
#include "api/task_queue/pending_task_safety_flag.h"
#include "modules/multipath/path_session.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/thread_annotations.h"

namespace webrtc {
namespace nearo {

// Real UDP transport of the multipath paths of one endpoint: every path of
// a `MultipathSession` is bound to its own UDP socket, `SendDatagram` is a
// `sendto` on it, and a receive thread forwards what arrives to the
// session's `OnDatagram` through the session's task queue.
//
// Threading:
//   - `AddPath`, `SetSession`, `Start` and every datagram send run on the
//     session queue (`Config::queue`). The sockets' file descriptors do not
//     change after `Start`, so the send path needs no lock.
//   - The receive thread only reads the sockets and posts tasks to the
//     session queue, so datagrams are delivered in arrival order, on the
//     session queue, never concurrently with a send.
//   - `Stop` runs on the session queue: it stops the receive thread, waits
//     for it and closes the sockets.
class UdpPathNetwork {
 public:
  struct Config {
    // Queue of the session this network feeds. Sends and receives run on
    // it; `Stop` has to be called on it as well.
    TaskQueueBase* queue = nullptr;
    // Local address the path sockets bind to.
    std::string bind_ip = "127.0.0.1";
    // Address the path sockets send to. The same 127.0.0.1 by default; a
    // link shaper (see nearo/deploy/link_shaper.cc) is addressed by giving
    // its own address here, with the bind address left on this side.
    std::string remote_ip = "127.0.0.1";
    // SO_RCVBUF of every path socket. The default absorbs a 40 Mbps burst
    // of a 300 ms RTT path with room to spare.
    int receive_buffer_bytes = 8 << 20;
  };

  explicit UdpPathNetwork(Config config);
  // Calls `Stop` when it is still running. If the queue is gone by then,
  // `Stop` must have been called on it first.
  ~UdpPathNetwork();

  UdpPathNetwork(const UdpPathNetwork&) = delete;
  UdpPathNetwork& operator=(const UdpPathNetwork&) = delete;

  // Binds a socket for `path_id` on `local_port` and aims it at
  // `remote_ip:remote_port`. Call before `Start`, on the session queue.
  // Returns false when the socket could not be created or bound.
  bool AddPath(const std::string& path_id,
               const std::string& remote_ip,
               uint16_t remote_port,
               uint16_t local_port);

  // The session `OnDatagram` is called on for everything the sockets
  // receive.
  void SetSession(multipath::MultipathSession* session);

  // Turns `path_id` into a blackhole: every send returns false ("path
  // down") without touching the socket, the way the harness's simulated
  // blackhole takes and drops packets. Call before `Start`.
  void DropPath(const std::string& path_id);

  // The `PathLink` of this endpoint: `MultipathSessionConfig::link`.
  multipath::PathLink* link() { return &link_; }

  // Spawns the receive thread. Call on the session queue, after every
  // `AddPath`.
  void Start();

  // Stops the receive thread and closes the sockets. Call on the session
  // queue. Idempotent.
  void Stop();

  // Datagrams the sockets could not send (ENOBUFS/EAGAIN and the like)
  // since `Start`.
  uint64_t send_drops() const { return send_drops_; }

 private:
  class EndpointLink : public multipath::PathLink {
   public:
    explicit EndpointLink(UdpPathNetwork* network) : network_(network) {}
    bool SendDatagram(const std::string& path_id,
                      std::span<const uint8_t> datagram) override;

   private:
    UdpPathNetwork* const network_;
  };

  struct PathSocket {
    std::string id;
    int fd = -1;
    sockaddr_in remote{};
  };

  void ReceiveLoop();
  // One send, counted and logged when the kernel does not take it.
  bool SendOrDrop(const std::string& path_id,
                  std::span<const uint8_t> datagram);

  const Config config_;
  EndpointLink link_;
  multipath::MultipathSession* session_ = nullptr;
  // Written before `Start` on the session queue, read-only afterwards.
  // Paths and the fd map: appended while running (a lease can arrive
  // after Start), read by the receive thread; guarded by the mutex.
  Mutex mutex_;
  std::vector<PathSocket> paths_ RTC_GUARDED_BY(mutex_);
  std::map<std::string, int> fd_by_path_ RTC_GUARDED_BY(mutex_);
  // Paths whose sends are silently dropped (scenario hook of the harness).
  std::map<std::string, bool> drop_paths_;
  std::thread receive_thread_;
  std::atomic<bool> running_{false};
  // Drops the receive tasks that are still queued when `Stop` runs.
  scoped_refptr<PendingTaskSafetyFlag> receive_flag_;
  std::atomic<uint64_t> send_drops_{0};
};

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_TRANSPORT_UDP_PATH_LINK_H_
