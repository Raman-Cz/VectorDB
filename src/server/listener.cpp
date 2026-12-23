#include "server/listener.h"

#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>

#include "base/plant.h"
#include "server/workers.h"

namespace vw::server {
namespace {

// A connection between two requests holds no thread: the library watches all of them with one
// thread. At most `max_in_work` requests are in work, from the end of the head until the answer is
// sent, and at most kMaxDrains connections read the rest of a refused body. So kReservedThreads are
// always left for `health`, `stats` and refusals. Without them, nobody could ask a busy server what
// it does.
constexpr size_t kReservedThreads = 8;
constexpr size_t kMaxDrains = 64;
constexpr size_t kMaxWaiting = 64;
constexpr size_t kRequestsPerConnection = 100'000;
constexpr time_t kSilenceSeconds = 5;  // for the whole head, for each read or write, and between two requests
constexpr time_t kDrainMs = 2'000;
constexpr uint64_t kMaxDrain = 64 << 20;

// Connections may use half of the files that this process may open. The database needs the others.
// The system gives a new socket the lowest free number, so a high number means many open files.
bool leaves_files_for_the_database(socket_t socket) {
  rlimit limit{};
  if (getrlimit(RLIMIT_NOFILE, &limit) != 0) return false;
  return static_cast<rlim_t>(socket) < limit.rlim_cur / 2 || VW_PLANT("server.connections_take_all_files");
}

// The stream of the library. It also knows how much of the body nobody has read yet.
class CountingStream final : public httplib::Stream {
 public:
  explicit CountingStream(socket_t socket) : stream_(socket, kSilenceSeconds, 0, kSilenceSeconds, 0) {}

  void expect_body(uint64_t bytes) { body_left_ = bytes; }
  uint64_t body_left() const { return body_left_; }

  ssize_t read(char* to, size_t size) override {
    const ssize_t got = stream_.read(to, size);
    if (got > 0) count(static_cast<size_t>(got));
    return got;
  }
  void consume_buffered(size_t size) override {
    stream_.consume_buffered(size);
    count(size);
  }

  // The rest only passes on.
  using httplib::Stream::write;
  ssize_t write(const char* bytes, size_t size) override { return stream_.write(bytes, size); }
  const char* buffered_data(size_t& size) const override { return stream_.buffered_data(size); }
  bool is_readable() const override { return stream_.is_readable(); }
  bool wait_readable() const override { return stream_.wait_readable(); }
  bool wait_writable() const override { return stream_.wait_writable(); }
  bool is_peer_alive() const override { return stream_.is_peer_alive(); }
  void get_remote_ip_and_port(std::string& ip, int& port) const override { stream_.get_remote_ip_and_port(ip, port); }
  void get_local_ip_and_port(std::string& ip, int& port) const override { stream_.get_local_ip_and_port(ip, port); }
  socket_t socket() const override { return stream_.socket(); }
  time_t duration() const override { return stream_.duration(); }
  void set_read_timeout(time_t seconds, time_t microseconds) override { stream_.set_read_timeout(seconds, microseconds); }
  void set_max_timeout(time_t milliseconds) override { stream_.set_max_timeout(milliseconds); }
  void set_read_interrupt(std::function<bool()> interrupted) override { stream_.set_read_interrupt(std::move(interrupted)); }
  void set_readable_hint() { stream_.set_readable_hint(); }
  void release_buffer() { stream_.release_buffer(); }

 private:
  void count(uint64_t bytes) { body_left_ -= std::min(bytes, body_left_); }

  httplib::detail::SocketStream stream_;
  uint64_t body_left_ = 0;
};

}  // namespace

// A connection as in the library, with one more step at its end. If we close a socket while bytes
// wait in it, the system tells the client "connection reset", and the client loses our refusal.
struct Listener::Connection final : httplib::Server::KeepAliveConnection {
  Connection(socket_t socket, Listener& server) : KeepAliveConnection(socket, server), listener(server), stream(socket) {}

  bool serve() override {
    return serve_on(stream, [this](httplib::Request& request) {
      // Without Content-Length, only the end of the connection ends the body.
      stream.expect_body(request.has_header("Transfer-Encoding") ? kMaxDrain : request.get_header_value_u64("Content-Length"));
    });
  }
  void release_buffers() override { stream.release_buffer(); }

  void shut_down(bool) override {
    if (stream.body_left() == 0 || VW_PLANT("server.refusal_gets_lost")) return;
    if (listener.drains_.fetch_add(1) < kMaxDrains) drop_rest_of_body();
    --listener.drains_;
  }
  void drop_rest_of_body() {
    // The client sees the end of the answer at once. If it closes then, this ends early.
    ::shutdown(sock, SHUT_WR);
    std::array<char, 16384> block;
    uint64_t left = std::min(stream.body_left(), kMaxDrain);
    stream.set_max_timeout(VW_PLANT("server.refused_client_keeps_its_thread") ? 0 : kDrainMs);
    while (left > 0) {
      const ssize_t got = stream.read(block.data(), std::min<uint64_t>(left, block.size()));
      if (got <= 0) return;
      left -= static_cast<uint64_t>(got);
    }
  }

  Listener& listener;
  CountingStream stream;
};

std::shared_ptr<httplib::Server::KeepAliveConnection> Listener::new_keep_alive_connection(socket_t socket) {
  try {
    return std::make_shared<Connection>(socket, *this);
  } catch (...) {
    ::close(socket);  // nobody owns it yet, and its client would wait for ever
    throw;
  }
}

Listener::Listener(size_t max_in_work) {
  new_task_queue = [max_threads = max_in_work + kReservedThreads + kMaxDrains] {
    return std::make_unique<Workers>(max_threads, kMaxWaiting).release();
  };
  // The library also sets SO_REUSEPORT. With it, another program could take a part of our requests.
  set_socket_options([](socket_t socket) {
    httplib::set_socket_opt(socket, SOL_SOCKET, VW_PLANT("server.port_is_shared") ? SO_REUSEPORT : SO_REUSEADDR, 1);
  });
  set_keep_alive_parking(!VW_PLANT("server.idle_connections_hold_threads"));
  set_accept_handler(leaves_files_for_the_database);
  set_keep_alive_max_count(kRequestsPerConnection);
  set_keep_alive_timeout(kSilenceSeconds);
  set_read_timeout(kSilenceSeconds);
  set_write_timeout(kSilenceSeconds);
  set_tcp_nodelay(true);
}

Result<uint16_t> Listener::take_port(const std::string& address, uint16_t port) {
  const int taken = port == 0 ? bind_to_any_port(address) : (bind_to_port(address, port) ? port : -1);
  if (taken <= 0) return Status(Code::kIoError, "the port is not free");
  return static_cast<uint16_t>(taken);
}

void Listener::start() {
  thread_ = std::thread([this] { accept_connections(); });
  wait_until_ready();
}

// An exception is almost certainly missing memory. The port and the idle connections stay, so the
// loop of the library can start again.
void Listener::accept_connections() {
  while (true) {
    try {
      listen_after_bind();
      return;
    } catch (...) {
      if (VW_PLANT("server.accept_loop_without_catch")) throw;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
}

void Listener::stop_and_wait() {
  stop();
  if (thread_.joinable()) thread_.join();
}

bool has_ipv6_loopback() {
  const int socket = ::socket(AF_INET6, SOCK_STREAM, 0);
  if (socket < 0) return false;
  sockaddr_in6 address{};
  address.sin6_family = AF_INET6;
  address.sin6_addr = in6addr_loopback;
  const bool works = ::bind(socket, static_cast<const sockaddr*>(static_cast<const void*>(&address)), sizeof address) == 0;
  ::close(socket);
  return works;
}

}  // namespace vw::server
