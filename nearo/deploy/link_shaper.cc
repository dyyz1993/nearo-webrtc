// Standalone link shaper for the nearo real link runs.
//
// The environment this runs on has no sch_netem (the kernel module is not
// built and cannot be loaded), so the fixed delay and the uniform loss the
// netem qdisc would put on the wire are applied by this process instead:
// a UDP middlebox on a second loopback address. The endpoints keep their
// real kernel UDP sockets; the impairment happens outside them, the way a
// netem qdisc sits outside the sending process.
//
// Layout (defaults): path i of a run has the endpoints on
// 127.0.0.1:(base+2i) and 127.0.0.1:(base+2i+1). The shaper binds the same
// ports on 127.0.0.2, the endpoints aim their sockets at it, and every
// datagram received on shaper port P is held for the tier delay of P,
// dropped with the configured probability, or forwarded to the endpoint
// socket of the same port P on the client address. A shaper port carries
// one direction of one path, so each way is shaped once and the RTT a
// session measures is twice the tier delay.
//
// Build: g++ -O2 -std=c++17 -pthread -o link_shaper link_shaper.cc
// Run:   ./link_shaper --port_base 43008 --paths 20 --tiers 100,125,150
//                      --loss 0.20
// A datagram is shaped once per direction: ports (base+2i) and
// (base+2i+1) both carry tier (i % tiers). Without --tiers every port uses
// the first tier delay, which makes a uniform RTT.
//
// The process holds no kernel state: stop it and the wire is back to the
// unshaped loopback.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <queue>
#include <random>
#include <csignal>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr size_t kMaxDatagram = 65536;
constexpr int kReceiveBufferBytes = 8 << 20;
constexpr int kPollTimeoutMs = 5;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct PortSpec {
  int fd = -1;
  int port = 0;
  int delay_ms = 0;
  // Plain mode: where the datagrams this port receives go (the endpoint
  // socket of the same port, on the client address).
  sockaddr_in peer{};
  // The datagram is sent from the shaper socket of the other half of the
  // path, so it arrives at the endpoint from the address its socket is
  // connected to: the endpoint sockets are connected UDP sockets and the
  // kernel drops everything from any other source.
  int send_fd = -1;
  // Pair mode: the two sides this port relays between - its client
  // (learned from the first datagram) and the relay port of the same
  // index on the client address. Every datagram is shaped on the way
  // through, and it leaves from this shaper socket, so both sides see
  // the shaper as their peer.
  sockaddr_in relay{};
  sockaddr_in client{};
  bool client_learned = false;
  bool pair = false;
};

struct InFlight {
  int64_t deliver_at_ms = 0;
  std::vector<uint8_t> data;
  // Where it goes: the endpoint socket of the same port, on the client
  // address.
  sockaddr_in peer{};
  // The shaper socket of the other half of the path sends it.
  int send_fd = -1;
  // Orders the queue by delivery time, earliest first.
  bool operator<(const InFlight& other) const {
    return deliver_at_ms > other.deliver_at_ms;
  }
};

std::atomic<bool> running{true};

void StopOnSignal(int) {
  running = false;
}

}  // namespace

int main(int argc, char** argv) {
  int port_base = 43008;
  int paths = 20;
  double loss = 0.0;
  uint64_t seed = 0;
  std::vector<int> tiers;  // One way delays in ms.
  const char* bind_ip = "127.0.0.2";
  const char* client_ip = "127.0.0.1";
  int client_port_base = 0;  // 0: the plain port-copy mode of the runs.
  int relay_port_base = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value_of = [&](const char* name) -> const char* {
      const std::string flag = std::string("--") + name + "=";
      if (arg.rfind(flag, 0) == 0) {
        // The value must outlive this loop iteration.
        return strdup(arg.substr(flag.size()).c_str());
      }
      std::fprintf(stderr, "flag %s needs a =value form\n", name);
      std::exit(2);
    };
    if (arg.rfind("--port_base=", 0) == 0) {
      port_base = std::atoi(value_of("port_base"));
    } else if (arg.rfind("--paths=", 0) == 0) {
      paths = std::atoi(value_of("paths"));
    } else if (arg.rfind("--loss=", 0) == 0) {
      loss = std::atof(value_of("loss"));
    } else if (arg.rfind("--seed=", 0) == 0) {
      seed = std::strtoull(value_of("seed"), nullptr, 10);
    } else if (arg.rfind("--bind_ip=", 0) == 0) {
      bind_ip = value_of("bind_ip");
    } else if (arg.rfind("--client_ip=", 0) == 0) {
      client_ip = value_of("client_ip");
    } else if (arg.rfind("--client_port_base=", 0) == 0) {
      client_port_base = std::atoi(value_of("client_port_base"));
    } else if (arg.rfind("--relay_port_base=", 0) == 0) {
      relay_port_base = std::atoi(value_of("relay_port_base"));
    } else if (arg.rfind("--tiers=", 0) == 0) {
      std::string list = value_of("tiers");
      size_t start = 0;
      while (start < list.size()) {
        const size_t comma = list.find(',', start);
        const size_t end =
            comma == std::string::npos ? list.size() : comma;
        tiers.push_back(std::atoi(list.substr(start, end - start).c_str()));
        start = end + 1;
      }
    } else {
      std::fprintf(stderr,
                   "unknown flag %s\n"
                   "usage: link_shaper --port_base=N --paths=N "
                   "--tiers=MS[,MS...] --loss=F [--seed=N] [--bind_ip=IP] "
                   "[--client_ip=IP]\n",
                   arg.c_str());
      return 2;
    }
  }
  if (tiers.empty()) {
    tiers.push_back(0);
  }
  if (seed == 0) {
    seed = std::random_device{}();
  }
  std::mt19937 rng(static_cast<uint32_t>(seed));

  sockaddr_in client{};
  client.sin_family = AF_INET;
  if (::inet_pton(AF_INET, client_ip, &client.sin_addr) != 1) {
    std::fprintf(stderr, "bad client ip '%s'\n", client_ip);
    return 1;
  }
  std::vector<PortSpec> ports;
  // Pair mode: the shaper fronts the RELAY ports, one client per
  // instance. The plain mode fronts the client ports themselves.
  const bool pair_mode = client_port_base > 0 && relay_port_base > 0;
  const int port_count = pair_mode ? paths : 2 * paths;
  for (int i = 0; i < port_count; ++i) {
    PortSpec spec;
    spec.port = pair_mode ? relay_port_base + i : port_base + i;
    spec.delay_ms = tiers[(pair_mode ? i : i / 2) % tiers.size()];
    spec.fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (spec.fd < 0) {
      std::fprintf(stderr, "socket: %s\n", std::strerror(errno));
      return 1;
    }
    int buffer = kReceiveBufferBytes;
    ::setsockopt(spec.fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    int flags = ::fcntl(spec.fd, F_GETFL, 0);
    ::fcntl(spec.fd, F_SETFL, flags | O_NONBLOCK);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(spec.port));
    if (::inet_pton(AF_INET, bind_ip, &address.sin_addr) != 1 ||
        ::bind(spec.fd, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) != 0) {
      std::fprintf(stderr, "bind %s:%d: %s\n", bind_ip, spec.port,
                   std::strerror(errno));
      return 1;
    }
    spec.pair = pair_mode;
    if (pair_mode) {
      spec.client = client;
      spec.client.sin_port =
          htons(static_cast<uint16_t>(client_port_base + i));
      spec.relay = client;
      spec.relay.sin_port = htons(static_cast<uint16_t>(spec.port));
    }
    // Plain mode: the endpoint port of the same number.
    spec.peer = client;
    spec.peer.sin_port =
        htons(static_cast<uint16_t>(pair_mode ? client_port_base + i
                                              : spec.port));
    ports.push_back(spec);
  }
  if (!pair_mode) {
    for (int i = 0; i < port_count; ++i) {
      // The other half of the path: base+2i pairs with base+2i+1.
      ports[static_cast<size_t>(i)].send_fd =
          ports[static_cast<size_t>(i ^ 1)].fd;
    }
  } else {
    for (int i = 0; i < port_count; ++i) {
      ports[static_cast<size_t>(i)].send_fd = ports[static_cast<size_t>(i)].fd;
    }
  }

  std::signal(SIGINT, StopOnSignal);
  std::signal(SIGTERM, StopOnSignal);

  std::priority_queue<InFlight> in_flight;
  uint64_t forwarded = 0;
  uint64_t dropped = 0;
  uint64_t held_bytes = 0;
  const int64_t start_ms = NowMs();
  std::uniform_real_distribution<double> unit(0.0, 1.0);

  std::fprintf(stderr,
               "link_shaper: %d ports from %d, tiers %d ms one way, loss "
               "%.0f%%, seed %llu\n",
               port_count, port_base, tiers.front(),
               loss * 100.0, static_cast<unsigned long long>(seed));
  for (const PortSpec& spec : ports) {
    std::fprintf(stderr, "  port %d: tier delay %d ms\n", spec.port,
                 spec.delay_ms);
  }

  std::vector<pollfd> fds;
  fds.reserve(ports.size());
  for (const PortSpec& spec : ports) {
    fds.push_back(pollfd{spec.fd, POLLIN, 0});
  }
  std::vector<uint8_t> buffer(kMaxDatagram);
  while (running) {
    // Wake up when the next datagram is due, or when a socket is readable.
    const int timeout =
        in_flight.empty()
            ? kPollTimeoutMs
            : static_cast<int>(std::max<int64_t>(
                  0, in_flight.top().deliver_at_ms - NowMs()));
    const int ready = ::poll(fds.data(), static_cast<nfds_t>(fds.size()),
                             std::min(timeout, kPollTimeoutMs) == 0
                                 ? 0
                                 : std::min(timeout, 1000));
    if (ready < 0 && errno != EINTR) {
      std::fprintf(stderr, "poll: %s\n", std::strerror(errno));
      break;
    }
    // Deliver everything that is due.
    const int64_t now = NowMs();
    while (!in_flight.empty() && in_flight.top().deliver_at_ms <= now) {
      InFlight packet = const_cast<InFlight&>(in_flight.top());
      in_flight.pop();
      const ssize_t sent =
          ::sendto(packet.send_fd, packet.data.data(), packet.data.size(),
                   MSG_DONTWAIT,
                   reinterpret_cast<const sockaddr*>(&packet.peer),
                   sizeof(packet.peer));
      if (sent >= 0) {
        ++forwarded;
        held_bytes += packet.data.size();
      } else {
        ++dropped;
      }
    }
    if (ready <= 0) {
      continue;
    }
    for (size_t index = 0; index < fds.size(); ++index) {
      if (fds[index].revents == 0) {
        continue;
      }
      fds[index].revents = 0;
      PortSpec& spec = ports[index];
      sockaddr_in packet_peer{};
      for (int reads = 0; reads < 64; ++reads) {
        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const ssize_t received =
            ::recvfrom(spec.fd, buffer.data(), buffer.size(), MSG_DONTWAIT,
                       reinterpret_cast<sockaddr*>(&from), &from_len);
        if (received <= 0) {
          break;
        }
        if (spec.pair) {
          // From the client: shape and forward to the relay. From the
          // relay: shape and forward to the client. The first datagram
          // from an unknown source is the client announcing itself.
          if (!spec.client_learned) {
            spec.client = from;
            spec.client_learned = true;
          }
          const bool from_client = from.sin_port == spec.client.sin_port;
          packet_peer = from_client ? spec.relay : spec.client;
        } else {
          packet_peer = spec.peer;
        }
        (void)from;
        if (unit(rng) < loss) {
          ++dropped;
          continue;
        }
        InFlight packet;
        packet.deliver_at_ms = NowMs() + spec.delay_ms;
        packet.data.assign(buffer.begin(),
                           buffer.begin() + static_cast<std::ptrdiff_t>(
                                               received));
        packet.peer = packet_peer;
        packet.send_fd = spec.send_fd;
        in_flight.push(std::move(packet));
      }
    }
  }
  for (const PortSpec& spec : ports) {
    ::close(spec.fd);
  }
  std::fprintf(stderr,
               "link_shaper: stopped after %lld s, forwarded %llu packets "
               "(%llu kB), dropped %llu\n",
               static_cast<long long>((NowMs() - start_ms) / 1000),
               static_cast<unsigned long long>(forwarded),
               static_cast<unsigned long long>(held_bytes / 1024),
               static_cast<unsigned long long>(dropped));
  return 0;
}
