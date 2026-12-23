// A server that has too much to do: slow clients, idle clients and too many clients.
#include <sys/resource.h>

#include <chrono>
#include <thread>

#include "unit/server_test_client.h"

using namespace vw;
using namespace vw::test;

namespace {

using Clients = std::vector<std::unique_ptr<RawClient>>;

server::ServerOptions with_places(size_t places) {
  server::ServerOptions options;
  options.max_in_work = places;
  return options;
}

double seconds_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// Asks until the answer has this status, because a place gets free a moment after the answer.
bool answers_soon(const ServerWorld& world, const std::string& path, const std::string& body, int status) {
  for (int i = 0; i < 200; ++i) {
    if (world.post(path, body).status == status) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

void check_that_only_health_and_stats_answer(const ServerWorld& world) {
  const auto start = std::chrono::steady_clock::now();
  const Reply refused = world.post("/v1/admin/flush", "{}");
  CHECK(refused.status == 429);
  CHECK(refused.code() == "resource_exhausted");
  CHECK(world.get("/v1/health").status == 200);
  CHECK(world.get("/v1/stats").status == 200);
  CHECK(seconds_since(start) < 3.0);  // a slow client loses its place after 5 s, so we did not wait for one
}

// Sets how many files this process may open, and sets it back at the end.
class FileLimit {
 public:
  explicit FileLimit(rlim_t files) {
    REQUIRE(getrlimit(RLIMIT_NOFILE, &before_) == 0);
    rlimit changed = before_;
    changed.rlim_cur = files;
    REQUIRE(setrlimit(RLIMIT_NOFILE, &changed) == 0);
  }
  ~FileLimit() { (void)setrlimit(RLIMIT_NOFILE, &before_); }
  FileLimit(const FileLimit&) = delete;
  FileLimit& operator=(const FileLimit&) = delete;

 private:
  rlimit before_{};
};

}  // namespace

TEST_CASE("health and stats answer while slow requests take all places") {
  const ServerWorld world(with_places(4));
  const std::string request = world.post_text("/v1/admin/flush", "{}");
  // Each client leaves out its last byte. 4 get a place. Without a limit, 20 would take all 12 threads.
  Clients slow;
  for (int i = 0; i < 20; ++i) {
    slow.push_back(std::make_unique<RawClient>(world.port));
    slow.back()->send(std::string_view(request).substr(0, request.size() - 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));  // so that they come in this order
  }
  check_that_only_health_and_stats_answer(world);
  int served = 0;
  for (const auto& client : slow) {
    client->send("}");
    const int status = client->read().status;
    CHECK((status == 200 || status == 429));
    served += status == 200 ? 1 : 0;
  }
  CHECK(served == 4);
  CHECK(answers_soon(world, "/v1/admin/flush", "{}", 200));  // the places are free again
}

TEST_CASE("a request that must have no body is refused before one arrives") {
  const ServerWorld world(with_places(4));
  const auto start = std::chrono::steady_clock::now();
  // Without this rule, 12 clients could hold all threads for as long as they send one byte every 4 s.
  for (const char* line : {"GET /v1/health", "GET /v1/stats", "GET /v1/collections/docs", "GET /v1/nothing", "HEAD /v1/health", "PUT /v1/nothing",
                           "OPTIONS /v1/stats", "BREW /v1/stats"}) {
    CAPTURE(line);
    RawClient client(world.port);
    client.send(std::string(line) + " HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Length: 500\r\n\r\n{");
    CHECK(client.read().status == 400);
    CHECK(client.closed());
  }
  // The body of an unknown path stays unread too.
  RawClient client(world.port);
  client.send("POST /v1/nothing HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Type: application/json\r\nContent-Length: 500\r\n\r\n{");
  CHECK(client.read().status == 404);
  CHECK(client.closed());
  CHECK(seconds_since(start) < 4.0);
}

TEST_CASE("a client that does not read its answer keeps its place, but not for long") {
  ServerWorld world(with_places(3));
  world.create_docs();
  const std::string text(4 << 20, 'a');
  std::vector<std::string> ids;
  for (int i = 0; i < 10; ++i) {
    ids.push_back(std::to_string(i));
    REQUIRE(world.post("/v1/collections/docs/rows/put", json{{"rows", {{{"id", ids.back()}, {"text", text}}}}}.dump()).status == 200);
  }
  Clients readers;
  for (int i = 0; i < 3; ++i) {
    readers.push_back(std::make_unique<RawClient>(world.port));
    readers.back()->send(world.post_text("/v1/collections/docs/rows/get", json{{"ids", ids}, {"include", {"text"}}}.dump()));
  }
  for (const auto& reader : readers) REQUIRE(reader->sees_a_body());  // now the answers wait for their readers
  check_that_only_health_and_stats_answer(world);

  // One client reads now, and gets everything. For the two others, the time is over.
  const auto complete = [](const Reply& reply) { return reply.status == 200 && reply.body.size() == std::stoul(reply.headers.at("content-length")); };
  CHECK(complete(readers[0]->read()));
  world.clock.advance(31'000);
  CHECK_FALSE(complete(readers[1]->read()));
  CHECK_FALSE(complete(readers[2]->read()));
  CHECK(answers_soon(world, "/v1/admin/flush", "{}", 200));
}

TEST_CASE("an answer counts in the common limit until it is sent") {
  server::ServerOptions options;
  options.all_answers = 64 << 20;
  const ServerWorld world(options);
  world.create_docs();
  const std::string text(4 << 20, 'a');
  std::vector<std::string> ids;
  for (int i = 0; i < 6; ++i) {
    ids.push_back(std::to_string(i));
    REQUIRE(world.post("/v1/collections/docs/rows/put", json{{"rows", {{{"id", ids.back()}, {"text", text}}}}}.dump()).status == 200);
  }
  const std::string path = "/v1/collections/docs/rows/get";
  const std::string body = json{{"ids", ids}, {"include", {"text"}}}.dump();  // 24 MiB
  RawClient first(world.port);
  RawClient second(world.port);
  for (RawClient* reader : {&first, &second}) {
    reader->send(world.post_text(path, body));
    REQUIRE(reader->sees_a_body());
  }
  const Reply third = world.post(path, body);
  CHECK(third.status == 429);
  CHECK(third.code() == "resource_exhausted");
  CHECK(world.get("/v1/stats").status == 200);
  CHECK(world.post(path, R"({"ids": ["nope"]})").status == 200);
  CHECK(first.read().body.size() > size_t{24} << 20);
  CHECK(answers_soon(world, path, body, 200));
}

TEST_CASE("idle connections hold no thread") {
  const FileLimit files(2'000);
  const ServerWorld world(with_places(4));
  // There are 12 threads. If an idle connection held one, the 13th client would wait for 5 s.
  const auto start = std::chrono::steady_clock::now();
  Clients idle;
  for (int i = 0; i < 200; ++i) {
    idle.push_back(std::make_unique<RawClient>(world.port));
    if (i % 2 == 0) continue;
    idle.back()->send(world.get_text("/v1/health"));
    REQUIRE(idle.back()->read().status == 200);
    REQUIRE(seconds_since(start) < 4.0);
  }
  CHECK(world.post("/v1/admin/flush", "{}").status == 200);
  CHECK(seconds_since(start) < 4.0);
  idle.back()->send(world.get_text("/v1/health"));  // an idle one is still welcome
  CHECK(idle.back()->read().status == 200);
}

TEST_CASE("connections leave half of the files to the database") {
  const ServerWorld world;
  const FileLimit files(400);  // each connection needs two here, because the client is in this process
  Clients clients;
  for (int i = 0; i < 150; ++i) clients.push_back(std::make_unique<RawClient>(world.port));
  int open = 0;
  for (const auto& client : clients) {
    client->send(world.get_text("/v1/health"));
    open += client->read().status == 200 ? 1 : 0;
  }
  CHECK(open > 50);
  CHECK(open <= 100);
  clients.clear();
  CHECK(answers_soon(world, "/v1/admin/flush", "{}", 200));
}

TEST_CASE("a stop does not cut an answer that is on its way") {
  ServerWorld world;
  world.create_docs();
  const std::string text(4 << 20, 'a');
  for (const char* id : {"a", "b", "c", "d", "e"}) {
    REQUIRE(world.post("/v1/collections/docs/rows/put", json{{"rows", {{{"id", id}, {"text", text}}}}}.dump()).status == 200);
  }
  RawClient reader(world.port);
  reader.send(world.post_text("/v1/collections/docs/rows/get", R"({"ids": ["a", "b", "c", "d", "e"], "include": ["text"]})"));
  REQUIRE(reader.sees_a_body());
  Status stopped;
  std::thread stopping([&] { stopped = world.server->stop(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const Reply reply = reader.read();
  stopping.join();
  CHECK(stopped.ok());
  CHECK(reply.status == 200);
  CHECK(reply.body.size() == std::stoul(reply.headers.at("content-length")));
}
