// One address that the server listens on: the HTTP library, with our limits.
// Promise: other programs cannot share the port. A client that sends a large request first and reads
// then still gets our refusal. This work never takes a thread from `health` and `stats`.
// Design: docs/API.md sections 1 and 9.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include "base/status.h"
#include "httplib/httplib.h"

namespace vw::server {

class Listener final : public httplib::Server {
 public:
  // At most `max_in_work` requests may be in work. The caller counts them.
  explicit Listener(size_t max_in_work);
  ~Listener() override { stop_and_wait(); }

  // Takes the port and returns its number. Port 0 takes any free one. `address` is 127.0.0.1 or ::1.
  Result<uint16_t> take_port(const std::string& address, uint16_t port);
  // The caller has set all handlers. Returns when clients can connect.
  void start();
  // Gives the port back and waits for the running requests.
  void stop_and_wait();

 private:
  struct Connection;
  std::shared_ptr<KeepAliveConnection> new_keep_alive_connection(socket_t socket) override;

  std::atomic<size_t> drains_ = 0;  // connections that read and drop the rest of a refused body
  std::thread thread_;              // runs the loop that accepts connections
};

// False if this machine cannot use ::1 at all.
bool has_ipv6_loopback();

}  // namespace vw::server
