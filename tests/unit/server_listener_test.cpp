// The two addresses of the server, and the end of a connection after a refusal.
#include <atomic>
#include <chrono>
#include <new>
#include <thread>

#include "server/workers.h"
#include "service/json.h"
#include "unit/server_test_client.h"

using namespace vw;
using namespace vw::test;

namespace {

// Another program that already listens on [::1], at a port that was free. It never answers.
class Stranger {
 public:
  Stranger() : socket_(::socket(AF_INET6, SOCK_STREAM, 0)) {
    sockaddr_in6 address = local_address_6(0);
    REQUIRE(::bind(socket_, as_sockaddr(address), sizeof address) == 0);
    REQUIRE(::listen(socket_, 1) == 0);
    socklen_t length = sizeof address;
    REQUIRE(::getsockname(socket_, static_cast<sockaddr*>(static_cast<void*>(&address)), &length) == 0);
    port = ntohs(address.sin6_port);
  }
  ~Stranger() { ::close(socket_); }
  Stranger(const Stranger&) = delete;
  Stranger& operator=(const Stranger&) = delete;

  int port = 0;

 private:
  int socket_;
};

struct SmallMachine {
  SimFs fs{1};
  SimClock clock;
  SimRandom random{1};
  Env env{fs, clock, random};
};

}  // namespace

TEST_CASE("the server answers on 127.0.0.1 and on [::1], with the same rules and the same limits") {
  server::ServerOptions options;
  options.api_key = "a-key-with-enough-letters";
  const ServerWorld world(options);
  const std::string key = "Authorization: Bearer a-key-with-enough-letters\r\n";
  for (const Loopback way : {Loopback::kIpv4, Loopback::kIpv6}) {
    const auto status_of = [&](const std::string& headers) {
      RawClient client(world.port, way);
      REQUIRE(client.connected());
      client.send("GET /v1/stats HTTP/1.1\r\nHost: " + headers + "\r\n");
      return client.read().status;
    };
    const std::string port = std::to_string(world.port) + "\r\n";
    CHECK(status_of("[::1]:" + port + key) == 200);
    CHECK(status_of("localhost:" + port + key) == 200);
    CHECK(status_of("localhost:" + port) == 401);
    CHECK(status_of("evil.com:" + port + key) == 403);
    CHECK(status_of("localhost:" + port + key + "Origin: http://localhost:" + port) == 403);
  }
  CHECK(world.server->address() == "http://127.0.0.1:" + std::to_string(world.port));
  REQUIRE_OK(world.server->stop());
  CHECK_FALSE(RawClient(world.port, Loopback::kIpv6).connected());
}

TEST_CASE("the server does not start if somebody else has the port on [::1]") {
  // A client that asks for localhost tries [::1] first. The stranger would get its key.
  const Stranger stranger;
  const int port = stranger.port;
  SmallMachine machine;
  server::ServerOptions options;
  options.port = static_cast<uint16_t>(port);
  const Status taken = server::HttpServer::start(machine.env, "db", options).status();
  CHECK(taken.code() == Code::kIoError);
  CHECK_MESSAGE(taken.message().find("[::1]:" + std::to_string(port)) != std::string::npos, taken.message());
  CHECK_MESSAGE(taken.message().find("Another program") != std::string::npos, taken.message());
  CHECK(machine.fs.operations() == 0);
  CHECK_FALSE(RawClient(port).connected());
}

TEST_CASE("a client that sends all of a large request before it reads still gets the refusal") {
  server::ServerOptions options;
  options.api_key = "a-key-with-enough-letters";
  const ServerWorld world(options);
  const std::string key = "Authorization: Bearer a-key-with-enough-letters\r\n";
  const auto refused = [&](const std::string& start, const std::string& headers, size_t size) {
    CAPTURE(start);
    CAPTURE(headers);
    RawClient client(world.port);
    client.send(start + " HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Length: " + std::to_string(size) + "\r\n" + headers + "\r\n");
    CHECK(client.send(std::string(size, ' ')));
    const Reply reply = client.read();
    CHECK(client.closed());
    return reply.status;
  };
  constexpr size_t kLarge = 5'000'000;
  const std::string type = "Content-Type: application/json\r\n";
  CHECK(refused("POST /v1/collections", type, kLarge) == 401);
  CHECK(refused("POST /v1/collections", key, kLarge) == 415);
  CHECK(refused("POST /v1/nothing", key + type, kLarge) == 404);
  CHECK(refused("PUT /v1/collections", key + type, kLarge) == 400);
  CHECK(refused("GET /v1/stats", key + type, kLarge) == 400);
  CHECK(refused("POST /v1/collections%2F", key + type, kLarge) == 400);
  CHECK(refused("POST /v1/collections", key + type + "Origin: http://evil.com\r\n", kLarge) == 403);
  CHECK(refused("POST /v1/collections", key + type, service::kMaxBody + 1) == 413);
}

TEST_CASE("a refused client cannot hold its connection by sending more and more") {
  const ServerWorld world;
  RawClient client(world.port);
  client.send("POST /v1/collections HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Length: 1000000\r\n\r\n");
  CHECK(client.read().status == 415);
  const auto start = std::chrono::steady_clock::now();
  // The server reads on for 2 s. A send after its close fails.
  while (client.send(" ")) {
    REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

TEST_CASE("the pool refuses a job when enough jobs wait, and does the others before it ends") {
  std::atomic<bool> closed = true;
  std::atomic<int> started = 0;
  std::atomic<int> done = 0;
  const auto job = [&] {
    ++started;
    while (closed) std::this_thread::yield();
    ++done;
  };
  server::Workers workers(1, 2);
  REQUIRE(workers.enqueue(job));
  while (started < 1) std::this_thread::yield();  // it waits no longer
  CHECK(workers.enqueue(job));
  CHECK(workers.enqueue(job));
  CHECK_FALSE(workers.enqueue(job));
  closed = false;
  workers.shutdown();
  CHECK(done == 3);
  CHECK_FALSE(workers.enqueue(job));
}

TEST_CASE("a job that throws ends only itself") {
  std::atomic<int> done = 0;
  server::Workers workers(1, 10);
  CHECK(workers.enqueue([] { throw std::bad_alloc(); }));
  CHECK(workers.enqueue([&] { ++done; }));
  workers.shutdown();
  CHECK(done == 1);
}
