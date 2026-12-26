/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#include "nearo/lease/http_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace webrtc {
namespace nearo {
namespace {

constexpr size_t kReadChunk = 4096;
constexpr int kServeTimeoutMs = 5000;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

const char* StatusText(int status) {
  switch (status) {
    case 200:
      return "OK";
    case 204:
      return "No Content";
    case 400:
      return "Bad Request";
    case 401:
      return "Unauthorized";
    case 404:
      return "Not Found";
    case 413:
      return "Payload Too Large";
    case 503:
      return "Service Unavailable";
    default:
      return "Error";
  }
}

std::string Lower(const std::string& value) {
  std::string out = value;
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

// Builds the wire bytes of one response.
std::string ResponseBytes(int status,
                          const std::string& content_type,
                          const std::string& body) {
  std::string head = "HTTP/1.1 " + std::to_string(status) + " " +
                     StatusText(status) + "\r\n";
  head += "Content-Type: " + content_type + "\r\n";
  head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  head += "Connection: close\r\n\r\n";
  return head + body;
}

}  // namespace

std::string HttpServer::Header(const Request& request,
                               const std::string& name) {
  for (const auto& header : request.headers) {
    if (header.first == name) {
      return header.second;
    }
  }
  return std::string();
}

HttpServer::HttpServer(Handler handler) : handler_(std::move(handler)) {}

HttpServer::~HttpServer() {
  Stop();
}

bool HttpServer::Start(const std::string& bind_ip, int port,
                       std::string* error) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    if (error != nullptr) {
      *error = std::string("socket: ") + std::strerror(errno);
    }
    return false;
  }
  int reuse = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  if (::inet_pton(AF_INET, bind_ip.c_str(), &address.sin_addr) != 1) {
    if (error != nullptr) {
      *error = "bad listen address '" + bind_ip + "'";
    }
    ::close(fd);
    return false;
  }
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0 ||
      ::listen(fd, 64) != 0) {
    if (error != nullptr) {
      *error = "listen " + bind_ip + ":" + std::to_string(port) + ": " +
               std::strerror(errno);
    }
    ::close(fd);
    return false;
  }
  const int flags = ::fcntl(fd, F_GETFL, 0);
  ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  listen_fd_ = fd;
  return true;
}

void HttpServer::Stop() {
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  while (!connections_.empty()) {
    Close(connections_.size() - 1);
  }
}

std::vector<pollfd> HttpServer::fds() const {
  std::vector<pollfd> out;
  if (listen_fd_ >= 0) {
    out.push_back(pollfd{listen_fd_, POLLIN, 0});
  }
  for (const Connection& connection : connections_) {
    out.push_back(pollfd{connection.fd, POLLIN, 0});
  }
  return out;
}

void HttpServer::Close(size_t index) {
  ::close(connections_[index].fd);
  connections_.erase(connections_.begin() +
                     static_cast<std::ptrdiff_t>(index));
}

void HttpServer::OnPollEvent(const pollfd& event, int64_t now_ms) {
  if (event.fd == listen_fd_) {
    if ((event.revents & POLLIN) != 0) {
      Accept(now_ms);
    }
    return;
  }
  // Dispatch by fd. At most one event per fd arrives per poll round, and
  // `Readable` is the only place a connection is removed here besides
  // `CloseIdle`, which runs at the loop boundary - never inside this
  // dispatch, so the index walk below stays valid.
  for (size_t i = 0; i < connections_.size(); ++i) {
    if (connections_[i].fd != event.fd) {
      continue;
    }
    if ((event.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0 &&
        (event.revents & POLLIN) == 0) {
      Close(i);
      return;
    }
    if ((event.revents & POLLIN) != 0) {
      Readable(i, now_ms);
    }
    return;
  }
}

void HttpServer::Accept(int64_t now_ms) {
  for (int accepted = 0; accepted < 16; ++accepted) {
    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const int fd =
        ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (fd < 0) {
      return;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    Connection connection;
    connection.fd = fd;
    connection.arrived_ms = now_ms;
    char ip[INET_ADDRSTRLEN] = {0};
    ::inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
    connection.client =
        std::string(ip) + ":" + std::to_string(ntohs(peer.sin_port));
    connections_.push_back(std::move(connection));
  }
}

// Reads one datagram worth of bytes into `into`, waiting up to a few poll
// rounds for the peer. False when the socket is done or the deadline
// passed.
bool ReadInto(int fd, std::string& into, int64_t deadline_ms) {
  std::vector<char> chunk(kReadChunk);
  const ssize_t received =
      ::recv(fd, chunk.data(), chunk.size(), MSG_DONTWAIT);
  if (received > 0) {
    into.append(chunk.data(), static_cast<size_t>(received));
    return true;
  }
  if (received == 0) {
    return false;
  }
  if (errno != EAGAIN && errno != EWOULDBLOCK) {
    return false;
  }
  pollfd wait = pollfd{fd, POLLIN, 0};
  ::poll(&wait, 1, 20);
  return NowMs() < deadline_ms;
}

// Drains the header block and the body of `connection.inbuf` into the
// parsed `request`, waiting on the socket while bytes are still missing.
// False on a malformed request, a peer that went away, or a deadline.
bool AssembleRequest(int fd, HttpServer::Connection& connection,
                     int64_t deadline_ms, HttpServer::Request* request) {
  size_t header_end = std::string::npos;
  size_t body_needed = 0;
  bool parsed = false;
  while (NowMs() < deadline_ms) {
    if (header_end == std::string::npos) {
      header_end = connection.inbuf.find("\r\n\r\n");
      if (header_end == std::string::npos) {
        if (!ReadInto(fd, connection.inbuf, deadline_ms)) {
          return false;
        }
        continue;
      }
      const std::string head = connection.inbuf.substr(0, header_end);
      size_t line_end = head.find("\r\n");
      const std::string request_line =
          head.substr(0, line_end == std::string::npos ? head.size()
                                                       : line_end);
      const size_t sp1 = request_line.find(' ');
      size_t sp2 = std::string::npos;
      if (sp1 != std::string::npos) {
        sp2 = request_line.find(' ', sp1 + 1);
      }
      if (sp1 == std::string::npos || sp2 == std::string::npos) {
        return false;
      }
      request->method = request_line.substr(0, sp1);
      request->target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
      request->client = connection.client;
      size_t pos = line_end == std::string::npos ? head.size()
                                                 : line_end + 2;
      while (pos < head.size()) {
        const size_t eol = head.find("\r\n", pos);
        const size_t take = eol == std::string::npos ? head.size() - pos
                                                     : eol - pos;
        const std::string line = head.substr(pos, take);
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
          size_t value_begin = colon + 1;
          while (value_begin < line.size() && line[value_begin] == ' ') {
            ++value_begin;
          }
          request->headers.emplace_back(Lower(line.substr(0, colon)),
                                        line.substr(value_begin));
        }
        if (eol == std::string::npos) {
          break;
        }
        pos = eol + 2;
      }
      const std::string content_length = HttpServer::Header(*request, "content-length");
      body_needed = content_length.empty()
                        ? 0
                        : static_cast<size_t>(std::strtoull(
                              content_length.c_str(), nullptr, 10));
      if (body_needed > webrtc::nearo::HttpServer::kMaxBodyBytes) {
        return false;
      }
      parsed = true;
    }
    if (parsed && connection.inbuf.size() - (header_end + 4) >=
                      body_needed) {
      request->body =
          connection.inbuf.substr(header_end + 4, body_needed);
      return true;
    }
    if (!ReadInto(fd, connection.inbuf, deadline_ms)) {
      return false;
    }
  }
  return false;
}

void HttpServer::Readable(size_t index, int64_t now_ms) {
  const int64_t deadline = now_ms + kServeTimeoutMs;
  Connection& connection = connections_[index];
  Request request;
  if (!AssembleRequest(connection.fd, connection, deadline, &request)) {
    Close(index);
    return;
  }
  Response response;
  ++requests_;
  handler_(request, &response);
  const std::string wire = ResponseBytes(response.status,
                                         response.content_type,
                                         response.body);
  // The response drains here: this thread has nothing better to do while
  // a control plane answer of a few hundred bytes is going out.
  size_t sent = 0;
  while (sent < wire.size() && NowMs() < deadline) {
    const std::string remaining = wire.substr(sent);
    const ssize_t n =
        ::send(connection.fd, remaining.data(), remaining.size(),
               MSG_DONTWAIT);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      break;
    }
    pollfd wait = pollfd{connection.fd, POLLOUT, 0};
    ::poll(&wait, 1, 20);
  }
  Close(index);
}

void HttpServer::CloseIdle(int64_t now_ms) {
  // Backwards by index: Close erases from `connections_` as it goes.
  for (size_t i = connections_.size(); i > 0; --i) {
    if (now_ms - connections_[i - 1].arrived_ms > kIdleTimeoutMs) {
      Close(i - 1);
    }
  }
}

}  // namespace nearo
}  // namespace webrtc
