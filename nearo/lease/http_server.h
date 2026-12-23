/*
 *  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property grant can be found
 *  in the file PATENTS in the same directory.
 */

#ifndef NEARO_LEASE_HTTP_SERVER_H_
#define NEARO_LEASE_HTTP_SERVER_H_

#include <cstdint>
#include <functional>
#include <poll.h>
#include <string>
#include <utility>
#include <vector>

namespace webrtc {
namespace nearo {

// A small HTTP/1.1 server for the control plane: one listen socket, one
// request per connection (`Connection: close` always - the control plane
// is low rate and a per request connection keeps the state machine free
// of keep alive bookkeeping), non blocking reads, a bounded blocking
// drain of the response.
//
// The handler runs inline on the caller's thread (the server's event
// loop), so it must not block.
//
// Limits: a request body larger than `kMaxBodyBytes` is rejected, a
// connection that has not finished its request within `kIdleTimeoutMs`
// of arriving is closed by `CloseIdle`, and a header block that never
// terminates fills the same body budget and is rejected.
class HttpServer {
 public:
  struct Request {
    std::string method;
    std::string target;  // Path plus query.
    // Header block, lowercased names, in arrival order.
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string client;  // ip:port of the peer.
  };

  struct Response {
    int status = 200;
    std::string content_type = "application/json";
    std::string body;
  };

  // Header value of `name` (case insensitive), empty when absent.
  static std::string Header(const Request& request, const std::string& name);

  using Handler = std::function<void(const Request&, Response*)>;

  static constexpr size_t kMaxBodyBytes = 64 * 1024;
  static constexpr int64_t kIdleTimeoutMs = 10000;

  explicit HttpServer(Handler handler);
  ~HttpServer();

  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  // Binds and listens. Returns false with `error` set on failure.
  bool Start(const std::string& bind_ip, int port, std::string* error);
  void Stop();

  // The poll fds of the listener and of every live connection.
  std::vector<pollfd> fds() const;
  // Dispatches one poll result.
  void OnPollEvent(const pollfd& event, int64_t now_ms);
  // Closes connections that have not finished their request in time.
  void CloseIdle(int64_t now_ms);

  // Requests that arrived since Start.
  uint64_t requests() const { return requests_; }

  // Per connection state (implementation detail, public only for the
  // assembly helper in the .cc).
  struct Connection {
    int fd = -1;
    std::string inbuf;
    std::string client;  // ip:port of the peer.
    int64_t arrived_ms = 0;
  };

 private:
  void Accept(int64_t now_ms);
  // Reads what arrived; serves the request once the body is complete.
  void Readable(size_t index, int64_t now_ms);
  // One full request/response cycle on a connected socket: blocking-ish
  // with a deadline, because this thread has nothing better to do while
  // the response of a control plane call is draining.
  void Serve(int fd, const Request& request);
  bool SendAll(int fd, const std::string& data, int64_t deadline_ms);
  void Close(size_t index);

  Handler handler_;
  int listen_fd_ = -1;
  std::vector<Connection> connections_;
  uint64_t requests_ = 0;
};

}  // namespace nearo
}  // namespace webrtc

#endif  // NEARO_LEASE_HTTP_SERVER_H_
