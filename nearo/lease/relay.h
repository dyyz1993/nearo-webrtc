/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_LEASE_RELAY_H_
#define NEARO_LEASE_RELAY_H_

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace webrtc {
namespace nearo {

// The media relay: one UDP socket per relay port, bound at startup for the
// whole configured range. A port learns the source addresses that send to
// it - at most two, the two endpoints of the session the path is leased
// to - and forwards every datagram from one to the other. A third source
// on a learned port is dropped and counted: a path belongs to exactly one
// session.
//
// Ports whose lease is free forward nothing (their learned set is reset
// when the lease goes away, so a recycled path cannot leak datagrams into
// a dead session). The lease store calls `ClearLearned` on allocation and
// release.
class RelayServer {
 public:
  // Binds every port of [min, max] on `bind_ip`. Returns false with
  // `error` set when a socket cannot be bound.
  bool Start(const std::string& bind_ip, int port_min, int port_max,
             std::string* error);
  void Stop();

  std::vector<pollfd> fds() const;
  // Forwards or learns one datagram on the socket of `event`.
  void OnPollEvent(const pollfd& event);

  // Forgets the learned endpoints of one port (lease recycled).
  void ClearLearned(int port);

  struct PortStats {
    int port = 0;
    uint64_t forwarded = 0;
    uint64_t received = 0;
    uint64_t dropped_third_party = 0;
    int learned = 0;
  };
  std::vector<PortStats> Stats() const;

 private:
  struct Port {
    int port = 0;
    int fd = -1;
    // The two endpoints this port relays between, in learn order.
    std::array<sockaddr_in, 2> peers{};
    int learned_count = 0;
    uint64_t forwarded = 0;
    uint64_t received = 0;
    uint64_t dropped_third_party = 0;
  };

  // Reads and relays one datagram. True when a datagram was read (the
  // socket may have more).
  bool RelayOne(Port* port);

  std::vector<Port> ports_;
  std::vector<uint8_t> buffer_;
  int port_min_ = 0;
};

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_LEASE_RELAY_H_
