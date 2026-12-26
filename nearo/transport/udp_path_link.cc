/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/transport/udp_path_link.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {
namespace nearo {
namespace {

// A datagram larger than this is not a multipath packet; it is dropped
// rather than read.
constexpr size_t kMaxDatagramBytes = 65536;
// Datagrams one receive thread reads per socket per poll round, so one busy
// path cannot starve the others.
constexpr int kMaxReadsPerSocketRound = 64;
// How often the receive thread wakes up while idle, which is also how long
// a `Stop` waits for the thread at most.
constexpr int kPollTimeoutMs = 100;

}  // namespace

UdpPathNetwork::UdpPathNetwork(Config config)
    : config_(config), link_(this) {
  RTC_DCHECK(config_.queue != nullptr);
}

UdpPathNetwork::~UdpPathNetwork() {
  Stop();
}

bool UdpPathNetwork::AddPath(const std::string& path_id,
                             const std::string& remote_ip,
                             uint16_t remote_port,
                             uint16_t local_port) {
  MutexLock lock(&mutex_);
  for (const PathSocket& path : paths_) {
    if (path.id == path_id) {
      RTC_LOG(LS_ERROR) << "udp path link: duplicate path id " << path_id;
      return false;
    }
    if (path.remote.sin_port == htons(remote_port) &&
        path.fd >= 0) {
      // Two paths at one remote port would pair with the same peer socket;
      // the far end could not tell them apart.
      RTC_LOG(LS_ERROR) << "udp path link: remote port " << remote_port
                        << " used twice (path " << path_id << ")";
      return false;
    }
  }
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    RTC_LOG(LS_ERROR) << "udp path link: socket for " << path_id << ": "
                      << std::strerror(errno);
    return false;
  }
  int buffer = config_.receive_buffer_bytes;
  if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer)) != 0) {
    RTC_LOG(LS_WARNING) << "udp path link: SO_RCVBUF for " << path_id
                        << ": " << std::strerror(errno);
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(local_port);
  if (::inet_pton(AF_INET, config_.bind_ip.c_str(), &address.sin_addr) != 1) {
    RTC_LOG(LS_ERROR) << "udp path link: bad bind ip '"
                      << config_.bind_ip << "'";
    ::close(fd);
    return false;
  }
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0) {
    RTC_LOG(LS_ERROR) << "udp path link: bind " << config_.bind_ip << ":"
                      << local_port << " for " << path_id << ": "
                      << std::strerror(errno);
    ::close(fd);
    return false;
  }
  sockaddr_in remote{};
  remote.sin_family = AF_INET;
  remote.sin_port = htons(remote_port);
  if (::inet_pton(AF_INET, remote_ip.c_str(), &remote.sin_addr) != 1) {
    RTC_LOG(LS_ERROR) << "udp path link: bad remote ip '" << remote_ip
                      << "'";
    ::close(fd);
    return false;
  }
  // `connect` on a UDP socket pins the peer: sends are one `send`, and the
  // kernel already drops datagrams from any other source.
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&remote),
                sizeof(remote)) != 0) {
    RTC_LOG(LS_ERROR) << "udp path link: connect " << remote_ip << ":"
                      << remote_port << " for " << path_id << ": "
                      << std::strerror(errno);
    ::close(fd);
    return false;
  }
  PathSocket path;
  path.id = path_id;
  path.fd = fd;
  path.remote = remote;
  paths_.push_back(std::move(path));
  fd_by_path_[path_id] = fd;
  return true;
}

void UdpPathNetwork::SetSession(multipath::MultipathSession* session) {
  RTC_DCHECK(!running_);
  session_ = session;
}

void UdpPathNetwork::DropPath(const std::string& path_id) {
  RTC_DCHECK(!running_);
  drop_paths_[path_id] = true;
}

void UdpPathNetwork::Start() {
  RTC_DCHECK(!running_);
  RTC_DCHECK(session_ != nullptr) << "SetSession before Start";
  {
    MutexLock lock(&mutex_);
    for (const PathSocket& path : paths_) {
      const int flags = ::fcntl(path.fd, F_GETFL, 0);
      if (flags >= 0) {
        ::fcntl(path.fd, F_SETFL, flags | O_NONBLOCK);
      }
      fd_by_path_[path.id] = path.fd;
    }
  }
  receive_flag_ = PendingTaskSafetyFlag::Create();
  running_ = true;
  receive_thread_ = std::thread([this] { ReceiveLoop(); });
}

void UdpPathNetwork::Stop() {
  if (!running_.exchange(false)) {
    return;
  }
  // Tasks the receive thread posted from here on carry a dead flag and are
  // dropped instead of reaching into the session.
  receive_flag_->SetNotAlive();
  if (receive_thread_.joinable()) {
    receive_thread_.join();
  }
  {
    MutexLock lock(&mutex_);
    for (const PathSocket& path : paths_) {
      if (path.fd >= 0) {
        ::close(path.fd);
      }
    }
    paths_.clear();
    fd_by_path_.clear();
  }
  session_ = nullptr;
}

bool UdpPathNetwork::EndpointLink::SendDatagram(
    const std::string& path_id,
    std::span<const uint8_t> datagram) {
  return network_->SendOrDrop(path_id, datagram);
}

void UdpPathNetwork::ReceiveLoop() {
  std::vector<uint8_t> buffer(kMaxDatagramBytes);
  while (running_) {
    // Paths may be added while the loop runs (a lease can arrive after
    // Start): rebuild the poll set from the mutex'd list every round.
    std::vector<pollfd> fds;
    std::vector<std::string> ids;
    {
      MutexLock lock(&mutex_);
      fds.reserve(paths_.size());
      ids.reserve(paths_.size());
      for (const PathSocket& path : paths_) {
        fds.push_back(pollfd{path.fd, POLLIN, 0});
        ids.push_back(path.id);
      }
    }
    if (fds.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(kPollTimeoutMs));
      continue;
    }
    const int ready = ::poll(fds.data(), static_cast<nfds_t>(fds.size()),
                             kPollTimeoutMs);
    if (ready <= 0) {
      if (ready < 0 && errno != EINTR) {
        RTC_LOG(LS_WARNING) << "udp path link: poll: "
                            << std::strerror(errno);
      }
      continue;
    }
    for (pollfd& entry : fds) {
      if (entry.revents == 0) {
        continue;
      }
      if (entry.revents & (POLLERR | POLLNVAL)) {
        RTC_LOG(LS_WARNING) << "udp path link: socket error on path fd "
                            << entry.fd;
        entry.revents = 0;
        continue;
      }
      for (int reads = 0; reads < kMaxReadsPerSocketRound; ++reads) {
        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const ssize_t received =
            ::recvfrom(entry.fd, buffer.data(), buffer.size(),
                       MSG_DONTWAIT | MSG_TRUNC,
                       reinterpret_cast<sockaddr*>(&from), &from_len);
        if (received < 0) {
          if (errno != EAGAIN && errno != EWOULDBLOCK) {
            RTC_LOG(LS_WARNING) << "udp path link: recvfrom: "
                                << std::strerror(errno);
          }
          break;
        }
        if (static_cast<size_t>(received) > buffer.size() || received == 0) {
          continue;
        }
        // The datagram is handed to the session on its queue, in arrival
        // order. The path id comes from the poll round's snapshot.
        if (session_ == nullptr || static_cast<size_t>(&entry - fds.data()) >=
                                       ids.size()) {
          continue;
        }
        const std::string path_id = ids[static_cast<size_t>(&entry - fds.data())];
        const std::vector<uint8_t> datagram(
            buffer.begin(),
            buffer.begin() + static_cast<std::ptrdiff_t>(received));
        TaskQueueBase* queue = config_.queue;
        multipath::MultipathSession* session = session_;
        auto flag = receive_flag_;
        queue->PostTask(SafeTask(
            flag, [session, path_id, datagram = std::move(datagram)]() {
              session->OnDatagram(path_id, datagram);
            }));
      }
      entry.revents = 0;
    }
  }
}

bool UdpPathNetwork::SendOrDrop(const std::string& path_id,
                                std::span<const uint8_t> datagram) {
  if (drop_paths_.find(path_id) != drop_paths_.end()) {
    return false;
  }
  int fd = -1;
  {
    MutexLock lock(&mutex_);
    const auto it = fd_by_path_.find(path_id);
    if (it == fd_by_path_.end()) {
      return false;
    }
    fd = it->second;
  }
  const ssize_t sent =
      ::send(fd, datagram.data(), datagram.size(), MSG_DONTWAIT);
  if (sent < 0 || static_cast<size_t>(sent) != datagram.size()) {
    const uint64_t drops = ++send_drops_;
    if (drops == 1 || drops % 1000 == 0) {
      RTC_LOG(LS_WARNING) << "udp path link: send on " << path_id
                          << " failed (" << drops << " drops total): "
                          << std::strerror(errno);
    }
    return false;
  }
  return true;
}

}  // namespace nearo
}  // namespace webrtc
