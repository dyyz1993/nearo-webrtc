/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/lease/relay.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace webrtc {
namespace nearo {
namespace {

constexpr size_t kMaxDatagram = 65536;
constexpr int kReceiveBufferBytes = 8 << 20;
constexpr int kMaxReadsPerRound = 64;

bool SamePeer(const sockaddr_in& a, const sockaddr_in& b) {
  return a.sin_family == b.sin_family && a.sin_port == b.sin_port &&
         a.sin_addr.s_addr == b.sin_addr.s_addr;
}

}  // namespace

bool RelayServer::Start(const std::string& bind_ip, int port_min,
                        int port_max, std::string* error) {
  port_min_ = port_min;
  buffer_.resize(kMaxDatagram);
  const int count = port_max - port_min + 1;
  ports_.resize(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    Port& port = ports_[static_cast<size_t>(i)];
    port.port = port_min + i;
    port.fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (port.fd < 0) {
      if (error != nullptr) {
        *error = std::string("relay socket: ") + std::strerror(errno);
      }
      Stop();
      return false;
    }
    int buffer = kReceiveBufferBytes;
    ::setsockopt(port.fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    const int flags = ::fcntl(port.fd, F_GETFL, 0);
    ::fcntl(port.fd, F_SETFL, flags | O_NONBLOCK);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port.port));
    if (::inet_pton(AF_INET, bind_ip.c_str(), &address.sin_addr) != 1) {
      if (error != nullptr) {
        *error = "bad relay bind address '" + bind_ip + "'";
      }
      Stop();
      return false;
    }
    if (::bind(port.fd, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) != 0) {
      if (error != nullptr) {
        *error = "relay bind " + bind_ip + ":" +
                 std::to_string(port.port) + ": " + std::strerror(errno);
      }
      Stop();
      return false;
    }
  }
  return true;
}

void RelayServer::Stop() {
  for (Port& port : ports_) {
    if (port.fd >= 0) {
      ::close(port.fd);
      port.fd = -1;
    }
    port.learned_count = 0;
  }
}

std::vector<pollfd> RelayServer::fds() const {
  std::vector<pollfd> out;
  out.reserve(ports_.size());
  for (const Port& port : ports_) {
    if (port.fd >= 0) {
      out.push_back(pollfd{port.fd, POLLIN, 0});
    }
  }
  return out;
}

bool RelayServer::RelayOne(Port* port) {
  sockaddr_in from{};
  socklen_t from_len = sizeof(from);
  const ssize_t received =
      ::recvfrom(port->fd, buffer_.data(), buffer_.size(), MSG_DONTWAIT,
                 reinterpret_cast<sockaddr*>(&from), &from_len);
  if (received <= 0) {
    return false;
  }
  ++port->received;
  // Which of the learned peers sent this, if either.
  int sender = -1;
  for (int i = 0; i < port->learned_count; ++i) {
    if (SamePeer(port->peers[i], from)) {
      sender = i;
      break;
    }
  }
  if (sender < 0) {
    if (port->learned_count < 2) {
      // A new endpoint joins: the first datagram of a session on this
      // path. Handshakes retry, so loss during learning converges.
      port->peers[port->learned_count] = from;
      ++port->learned_count;
      return true;
    }
    // A third address on a leased path: not this session's traffic.
    ++port->dropped_third_party;
    return true;
  }
  if (port->learned_count < 2) {
    // One endpoint so far: nothing to relay to yet.
    return true;
  }
  const sockaddr_in& dest = port->peers[sender == 0 ? 1 : 0];
  const ssize_t sent =
      ::sendto(port->fd, buffer_.data(), static_cast<size_t>(received),
               MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&dest),
               sizeof(dest));
  if (sent >= 0) {
    ++port->forwarded;
  }
  return true;
}

void RelayServer::OnPollEvent(const pollfd& event) {
  for (Port& port : ports_) {
    if (port.fd != event.fd) {
      continue;
    }
    if ((event.revents & POLLIN) == 0) {
      return;
    }
    for (int reads = 0; reads < kMaxReadsPerRound; ++reads) {
      if (!RelayOne(&port)) {
        return;  // The socket is drained.
      }
    }
    return;
  }
}

void RelayServer::ClearLearned(int port_number) {
  for (Port& port : ports_) {
    if (port.port == port_number) {
      port.learned_count = 0;
      return;
    }
  }
}

std::vector<RelayServer::PortStats> RelayServer::Stats() const {
  std::vector<PortStats> out;
  out.reserve(ports_.size());
  for (const Port& port : ports_) {
    PortStats stats;
    stats.port = port.port;
    stats.forwarded = port.forwarded;
    stats.received = port.received;
    stats.dropped_third_party = port.dropped_third_party;
    stats.learned = port.learned_count;
    out.push_back(stats);
  }
  return out;
}

}  // namespace nearo
}  // namespace webrtc
