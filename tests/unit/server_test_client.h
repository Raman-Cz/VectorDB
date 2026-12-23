// A client on a raw socket. It sends exactly the given bytes, also wrong ones, which a normal HTTP
// client refuses to do.
#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "json/json.hpp"
#include "server/http_server.h"
#include "test_util.h"
#include "unit/engine_test_machine.h"

namespace vw::test {

using nlohmann::json;

struct Reply {
  int status = 0;  // 0: the server closed the connection without an answer
  std::map<std::string, std::string> headers;  // names in lower case
  std::string body;
  std::string code() const {
    const json parsed = json::parse(body, nullptr, false);
    return parsed.is_object() && parsed.contains("error") ? parsed["error"].value("code", "") : "";
  }
};

inline sockaddr_in local_address(int port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return address;
}
inline sockaddr_in6 local_address_6(int port) {
  sockaddr_in6 address{};
  address.sin6_family = AF_INET6;
  address.sin6_port = htons(static_cast<uint16_t>(port));
  address.sin6_addr = in6addr_loopback;
  return address;
}
template <typename Address>
const sockaddr* as_sockaddr(const Address& address) { return static_cast<const sockaddr*>(static_cast<const void*>(&address)); }

enum class Loopback { kIpv4, kIpv6 };

class RawClient {
 public:
  explicit RawClient(int port, Loopback way = Loopback::kIpv4) : socket_(::socket(way == Loopback::kIpv4 ? AF_INET : AF_INET6, SOCK_STREAM, 0)) {
    REQUIRE(socket_ >= 0);
    timeval limit{20, 0};
    ::setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    const int on = 1;
#ifdef SO_NOSIGPIPE
    ::setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    const sockaddr_in address = local_address(port);
    const sockaddr_in6 address_6 = local_address_6(port);
    connected_ = (way == Loopback::kIpv4 ? ::connect(socket_, as_sockaddr(address), sizeof address)
                                         : ::connect(socket_, as_sockaddr(address_6), sizeof address_6)) == 0;
  }
  ~RawClient() { ::close(socket_); }
  RawClient(const RawClient&) = delete;
  RawClient& operator=(const RawClient&) = delete;

  bool connected() const { return connected_; }
  // False if the server closed the connection before it took everything.
  bool send(std::string_view bytes) {
    while (!bytes.empty()) {
      const ssize_t sent = ::send(socket_, bytes.data(), bytes.size(), 0);
      if (sent <= 0) return false;
      bytes.remove_prefix(static_cast<size_t>(sent));
    }
    return true;
  }
  void finish_sending() { ::shutdown(socket_, SHUT_WR); }

  // Reads one answer. The next one stays in the buffer.
  // The answer to a HEAD has the length of a body, but no body.
  Reply read(bool has_body = true) {
    Reply reply;
    size_t end = 0;
    while ((end = buffer_.find("\r\n\r\n")) == std::string::npos) {
      if (!read_more()) return reply;
    }
    std::string head = buffer_.substr(0, end + 2);
    buffer_.erase(0, end + 4);
    reply.status = std::stoi(head.substr(head.find(' ') + 1, 3));
    head.erase(0, head.find("\r\n") + 2);
    while (!head.empty()) {
      const size_t line_end = head.find("\r\n");
      const size_t colon = head.find(':');
      std::string name = head.substr(0, colon);
      for (char& letter : name) letter = static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
      reply.headers[name] = head.substr(colon + 2, line_end - colon - 2);
      head.erase(0, line_end + 2);
    }
    const size_t length = reply.headers.contains("content-length") ? std::stoul(reply.headers["content-length"]) : 0;
    if (!has_body) return reply;
    while (buffer_.size() < length && read_more()) {
    }
    reply.body = buffer_.substr(0, length);
    buffer_.erase(0, length);
    return reply;
  }
  // Waits until the server has begun to send the body of an answer. read() still gives all of it.
  bool sees_a_body() {
    size_t end = 0;
    while ((end = buffer_.find("\r\n\r\n")) == std::string::npos || buffer_.size() == end + 4) {
      if (!read_more()) return false;
    }
    return true;
  }
  // True if the server closes the connection and sends nothing more.
  bool closed() { return buffer_.empty() && !read_more(); }

 private:
  bool read_more() {
    char block[65536];
    const ssize_t got = ::recv(socket_, block, sizeof block, 0);
    if (got <= 0) return false;
    buffer_.append(block, static_cast<size_t>(got));
    return true;
  }

  int socket_;
  bool connected_ = false;
  std::string buffer_;
};

// No test may open a server that other machines can reach, also not one with a planted bug. A new
// file gets the lowest free number, so the first numbers are enough.
inline void end_if_others_can_reach_us() {
  for (int file = 0; file < 4096; ++file) {
    int listens = 0;
    socklen_t size = sizeof listens;
    if (::getsockopt(file, SOL_SOCKET, SO_ACCEPTCONN, &listens, &size) != 0 || listens == 0) continue;
    sockaddr_storage address{};
    size = sizeof address;
    if (::getsockname(file, static_cast<sockaddr*>(static_cast<void*>(&address)), &size) != 0) continue;
    const void* bytes = &address;
    const bool local = address.ss_family == AF_INET ? static_cast<const sockaddr_in*>(bytes)->sin_addr.s_addr == htonl(INADDR_LOOPBACK)
                       : address.ss_family == AF_INET6 ? IN6_IS_ADDR_LOOPBACK(&static_cast<const sockaddr_in6*>(bytes)->sin6_addr) != 0
                                                       : address.ss_family == AF_UNIX;
    if (local) continue;
    std::fputs("a server of this test listened on another address than 127.0.0.1 and [::1]\n", stderr);
    ::_exit(1);
  }
}

// A server on a simulated disk and clock, on a free port.
struct ServerWorld {
  explicit ServerWorld(server::ServerOptions options = {}) {
    options.port = 0;
    options.database = manual_options();
    server = must(server::HttpServer::start(env, "db", options));
    end_if_others_can_reach_us();
    port = std::stoi(server->address().substr(server->address().rfind(':') + 1));
    host = "127.0.0.1:" + std::to_string(port);
  }

  // Sends the text and returns the answer.
  Reply raw(std::string_view text) const {
    RawClient client(port);
    REQUIRE(client.connected());
    client.send(text);
    return client.read();
  }
  std::string get_text(const std::string& path, const std::string& more_headers = "") const {
    return "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\n" + more_headers + "\r\n";
  }
  std::string post_text(const std::string& path, const std::string& body, const std::string& more_headers = "") const {
    return "POST " + path + " HTTP/1.1\r\nHost: " + host + "\r\nContent-Type: application/json\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n" + more_headers + "\r\n" + body;
  }
  Reply get(const std::string& path, const std::string& more_headers = "") const { return raw(get_text(path, more_headers)); }
  Reply post(const std::string& path, const std::string& body, const std::string& more_headers = "") const {
    return raw(post_text(path, body, more_headers));
  }
  void create_docs() const {
    REQUIRE(post("/v1/collections", R"({"name": "docs", "vectors": {"v1": {"dim": 2, "metric": "cosine"}}, "text": ["body"], "fields": {"tenant": "string"}})").status == 200);
  }

  SimFs fs{1};
  SimClock clock;
  SimRandom random{1};
  Env env{fs, clock, random};
  std::unique_ptr<server::HttpServer> server;
  int port = 0;
  std::string host;
};

}  // namespace vw::test
