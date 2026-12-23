// How the server treats requests: normal ones, broken ones, large ones and slow ones.
#include <future>
#include <thread>

#include "server/body.h"
#include "unit/server_test_client.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("every path of the contract reaches its call") {
  const ServerWorld world;
  world.create_docs();
  const auto post = [&](const std::string& path, const std::string& body) {
    const Reply reply = world.post(path, body);
    CHECK_MESSAGE(reply.status == 200, path, " -> ", reply.body);
    return reply.status == 200 ? json::parse(reply.body) : json();
  };
  const std::string docs = "/v1/collections/docs";
  CHECK(post(docs + "/rows/put", R"({"rows": [{"id": "a", "vector": [0.1, 0.2], "text": "hello"}, {"id": "b"}]})").at("inserted") == 2);
  CHECK(post(docs + "/rows/set", R"({"rows": [{"id": "a", "metadata": {"tenant": "t1"}}]})").at("changed") == 1);
  CHECK(post(docs + "/rows/get", R"({"ids": ["a"]})").at("rows")[0].at("metadata") == json{{"tenant", "t1"}});
  CHECK(post(docs + "/rows/list", "{}").at("total") == 2);
  CHECK(post(docs + "/search", R"({"vector": [1, 0], "k": 1})").at("results")[0].at("id") == "a");
  CHECK(post(docs + "/quality", R"({"samples": 5})").at("sample_size") == 1);
  CHECK(post(docs + "/rows/delete", R"({"ids": ["b"]})").at("deleted") == 1);
  CHECK(post(docs + "/fields", R"({"add_text": "title"})").at("name") == "docs");
  CHECK(post("/v1/admin/flush", "{}").at("seq") == 5);
  CHECK(json::parse(world.get("/v1/collections").body).at("collections").size() == 1);
  CHECK(json::parse(world.get(docs).body).at("text") == json{"body", "title"});
  CHECK(json::parse(world.get("/v1/stats").body).at("seq") == 5);
  CHECK(world.get("/v1/health").body == R"({"state":"ready"})");
  CHECK(world.raw("DELETE " + docs + " HTTP/1.1\r\nHost: " + world.host + "\r\n\r\n").status == 200);
  CHECK(post("/v1/admin/merge", "{}") == json::object());
  CHECK(post("/v1/admin/purge", "{}").at("target_seq") == 6);
  CHECK(post("/v1/admin/check", "{}").at("ok") == true);
  CHECK(world.post("/v1/admin/backup", R"({"name": "x"})").status == 400);  // no folder was named
}

TEST_CASE("errors of the service keep their code, their number and their row") {
  const ServerWorld world;
  world.create_docs();
  const Reply wrong_row = world.post("/v1/collections/docs/rows/put", R"({"rows": [{"id": "a"}, {"id": 5}]})");
  CHECK(wrong_row.status == 400);
  CHECK(json::parse(wrong_row.body).at("error").at("row") == 1);
  CHECK(world.post("/v1/collections/nope/rows/list", "{}").status == 404);
  CHECK(world.post("/v1/collections", R"({"name": "docs"})").status == 409);
  CHECK(world.post("/v1/collections/docs/rows/list", R"({"collection": "docs"})").status == 400);
  CHECK(world.post("/v1/admin/flush", "").status == 200);  // no body means {}
}

TEST_CASE("an unknown path or method is not_found in JSON") {
  const ServerWorld world;
  for (const char* line : {"GET /", "GET /v1", "GET /v2/stats", "POST /v1/stats", "GET /v1/collections/docs/rows/put", "PUT /v1/collections/docs",
                           "PATCH /v1/collections", "DELETE /v1/collections", "GET /v1/collections/a/b", "GET /v1/collections/%2e%2e/%2e%2e",
                           "BREW /v1/stats", "GET /../../etc/passwd"}) {
    CAPTURE(line);
    const Reply reply = world.raw(std::string(line) + " HTTP/1.1\r\nHost: " + world.host + "\r\n\r\n");
    CHECK((reply.status == 404 || reply.status == 400));
    CHECK_FALSE(reply.code().empty());
  }
  CHECK(world.get("/v1/nothing").code() == "not_found");
  CHECK(world.get("/v1/stats?x=1").status == 400);
}

TEST_CASE("an address with an escape or another odd byte never reaches a collection") {
  const ServerWorld world;
  world.create_docs();
  const std::string docs = "/v1/collections/docs";
  CHECK(world.post(docs + "/rows/put", R"({"rows": [{"id": "a"}]})").status == 200);
  const uint64_t seq = world.server->database().stats().seq;
  const auto refused = [&](const std::string& method, const std::string& target, const std::string& body = "") {
    CAPTURE(method);
    CAPTURE(target);
    std::string text = method + " " + target + " HTTP/1.1\r\nHost: " + world.host + "\r\n";
    if (method == "POST") text += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    const Reply reply = world.raw(text + "\r\n" + body);
    CHECK(reply.status == 400);
    CHECK(reply.code() == "invalid_argument");
  };
  // The library turns %2F into "/" before it looks for the route. So "docs/" would drop "docs".
  for (const std::string& end : {"%2F", "%2f", "%u0064", "%00", "%", "%64", "%2e", "//", "/..", "\\", "\x7f", "\xc3\xa9", "?", "?x=1", "#a", "%3f"}) {
    refused("DELETE", docs + end);
    refused("GET", docs + end);
    refused("POST", docs + end, "{}");
  }
  for (const std::string& target : {"/v1/collections/%64ocs", "/v1/collections/%u0064ocs", "/v1/collections//docs", "/v1/collections/x/../docs", "//v1/collections/docs",
                                    "/v1/collections/docs%2Frows%2Fput", "/v1/collections/docs/rows%2Fput", "/v1/collections%2Fdocs", "/v1\\collections/docs"}) {
    refused("DELETE", target);
    refused("GET", target);
    refused("POST", target, R"({"rows": [{"id": "stolen"}]})");
  }
  // These have a correct form, but no collection has such a name. The library takes "docs/" for "docs".
  for (const std::string& end : {"/", "/.", ".", "/rows/"}) CHECK(world.raw("DELETE " + docs + end + " HTTP/1.1\r\nHost: " + world.host + "\r\n\r\n").status == 404);
  CHECK(world.server->database().stats().seq == seq);
  CHECK(world.get(docs).status == 200);
}

TEST_CASE("broken requests get an answer and close the connection") {
  const ServerWorld world;
  const std::string host = "Host: " + world.host + "\r\n";
  const auto refused = [&](const std::string& text, int status) {
    CAPTURE(text.substr(0, 200));
    RawClient client(world.port);
    client.send(text);
    const Reply reply = client.read();
    CHECK(reply.status == status);
    CHECK_FALSE(reply.code().empty());
    CHECK(client.closed());
  };
  refused("hello\r\n\r\n", 400);
  refused("GET /v1/stats\r\n\r\n", 400);
  refused("GET /v1/stats HTTP/2.0\r\n" + host + "\r\n", 400);
  refused("GET  /v1/stats HTTP/1.1\r\n" + host + "\r\n", 400);
  refused("GET /v1/stats HTTP/1.1\r\n" + host + "no colon\r\n\r\n", 400);
  refused("GET /v1/stats HTTP/1.1\r\n" + host + "X: " + std::string(10'000, 'a') + "\r\n\r\n", 400);
  std::string many = "GET /v1/stats HTTP/1.1\r\n" + host;
  for (int i = 0; i < 200; ++i) many += "X-" + std::to_string(i) + ": 1\r\n";
  refused(many + "\r\n", 400);
  refused("GET /" + std::string(8'200, 'a') + " HTTP/1.1\r\n" + host + "\r\n", 413);
  const std::string post = "POST /v1/admin/flush HTTP/1.1\r\n" + host + "Content-Type: application/json\r\n";
  refused(post + "Content-Length: -1\r\n\r\n", 400);
  refused(post + "Content-Length: 2, 2\r\n\r\n{}", 400);
  refused(post + "Content-Length: 2\r\nContent-Length: 3\r\n\r\n{}", 400);
  refused(post + "Content-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n", 400);
  refused(post + "Transfer-Encoding: gzip\r\n\r\n", 400);
  refused("GET /v1/stats HTTP/1.1\r\n" + host + "Content-Length: 5\r\n\r\nhello", 400);
}

TEST_CASE("an upgrade to a WebSocket passes the same rules and never happens") {
  const ServerWorld world;
  const std::string upgrade = "Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n";
  CHECK(world.get("/v1/stats", upgrade + "Origin: https://evil.com\r\n").status == 403);
  for (const char* path : {"/v1/stats", "/nothing"}) {
    const Reply reply = world.get(path, upgrade);
    CHECK(reply.status != 101);
    CHECK(reply.status > 0);
  }
}

TEST_CASE("many requests on one connection") {
  const ServerWorld world;
  RawClient client(world.port);
  for (int i = 0; i < 200; ++i) {
    client.send(world.get_text("/v1/health"));
    REQUIRE(client.read().status == 200);
  }
  // Two requests in one packet get two answers.
  client.send(world.get_text("/v1/health") + world.get_text("/v1/stats"));
  CHECK(client.read().body == R"({"state":"ready"})");
  CHECK(json::parse(client.read().body).at("seq") == 0);
}

TEST_CASE("a body above 64 MiB is refused before it arrives") {
  const ServerWorld world;
  const std::string head = "POST /v1/admin/flush HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Type: application/json\r\n";
  Reply reply = world.raw(head + "Content-Length: " + std::to_string((64 << 20) + 1) + "\r\n\r\n");
  CHECK(reply.status == 413);
  CHECK(reply.code() == "too_large");
  reply = world.raw(head + "Content-Length: 18446744073709551615\r\n\r\n");
  CHECK(reply.status == 413);
}

TEST_CASE("a chunked body is refused, because it escapes the time limit") {
  const ServerWorld world;
  RawClient client(world.port);
  client.send("POST /v1/collections HTTP/1.1\r\nHost: " + world.host +
              "\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\ne\r\n{\"name\": \"new\"}\r\n0\r\n\r\n");
  const Reply reply = client.read();
  CHECK(reply.status == 400);
  CHECK(reply.body.find("Content-Length") != std::string::npos);
  CHECK(client.closed());
  CHECK(world.server->database().stats().seq == 0);
}

TEST_CASE("a body with an encoding is refused with its reason") {
  const ServerWorld world;
  for (const std::string method : {"POST /v1/collections", "DELETE /v1/collections/docs"}) {
    const Reply reply = world.raw(method + " HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Type: application/json\r\nContent-Encoding: gzip\r\nContent-Length: 2\r\n\r\n{}");
    CHECK(reply.status == 415);
    CHECK_MESSAGE(reply.body.find("content encoding") != std::string::npos, reply.body);
  }
  // Without a length, nobody can check the type of the body, so this is refused too.
  CHECK(world.raw("DELETE /v1/collections/docs HTTP/1.1\r\nHost: " + world.host + "\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n").status == 400);
}

TEST_CASE("a body shorter than its length changes nothing") {
  const ServerWorld world;
  RawClient client(world.port);
  client.send("POST /v1/collections HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Type: application/json\r\nContent-Length: 500\r\n\r\n{\"name\": \"new\"}");
  client.finish_sending();
  const Reply reply = client.read();
  CHECK(reply.status == 400);
  CHECK(reply.code() == "invalid_argument");
  CHECK(client.closed());
  CHECK(world.server->database().stats().seq == 0);
}

TEST_CASE("a client that sends its body very slowly loses its place") {
  ServerWorld world;
  RawClient client(world.port);
  client.send("POST /v1/admin/flush HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Type: application/json\r\nContent-Length: 500\r\n\r\n");
  // Every byte comes in time, but the whole body does not. The clock of the test does not wait.
  Reply reply;
  std::future<Reply> answer = std::async(std::launch::async, [&] { return client.read(); });
  for (int i = 0; i < 400 && answer.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout; ++i) {
    world.clock.advance(1'000);
    client.send(" ");
  }
  reply = answer.get();
  CHECK(reply.status == 400);
  CHECK(json::parse(reply.body).at("error").at("message") == "the body took too long to arrive");
}

TEST_CASE("a client that says nothing loses its place after 5 seconds") {
  const ServerWorld world;
  RawClient silent(world.port);
  RawClient half(world.port);
  half.send("GET /v1/stats HTTP/1.1\r\nHost: ");
  const auto start = std::chrono::steady_clock::now();
  CHECK(silent.closed());
  half.read();
  CHECK(half.closed());
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  CHECK(seconds > 3.0);
  CHECK(seconds < 12.0);
}

TEST_CASE("all bodies together have a limit") {
  const auto memory = std::make_shared<service::MemoryLimit>(server::kAllBodies);
  SimClock clock;
  const std::atomic<bool> stopping = false;
  const std::string block(1 << 20, ' ');
  {
    std::vector<std::unique_ptr<server::BodyBuffer>> bodies;
    for (int i = 0; i < 4; ++i) {
      bodies.push_back(std::make_unique<server::BodyBuffer>(memory, clock, 1000, stopping));
      for (int j = 0; j < 64; ++j) CHECK(bodies.back()->add(block));
    }
    server::BodyBuffer next(memory, clock, 1000, stopping);
    CHECK_FALSE(next.add(block));
    CHECK(next.refusal().http_status == 429);
    CHECK(next.refusal().code == "resource_exhausted");
  }
  server::BodyBuffer later(memory, clock, 1000, stopping);
  CHECK(later.add(block));
}

TEST_CASE("the server writes its address into LOCK, and a taken port leaves the folder alone") {
  const ServerWorld world;
  const Bytes note = *world.fs.content("db/LOCK");
  CHECK_MESSAGE(as_text(note).find(world.server->address()) != std::string_view::npos, std::string(as_text(note)));
  SimFs other(2);
  SimClock clock;
  SimRandom random(2);
  Env env{other, clock, random};
  server::ServerOptions options;
  options.port = static_cast<uint16_t>(world.port);
  const Status taken = server::HttpServer::start(env, "db", options).status();
  CHECK(taken.code() == Code::kIoError);
  CHECK(taken.message().find("in use") != std::string::npos);
  CHECK(other.operations() == 0);
}

TEST_CASE("a server that cannot open its folder gives the port back") {
  uint16_t port = 0;
  {
    const ServerWorld world;
    port = static_cast<uint16_t>(world.port);
  }
  SimFs fs(3);
  SimClock clock;
  SimRandom random(3);
  Env env{fs, clock, random};
  server::ServerOptions options;
  options.port = port;
  options.database = manual_options();
  REQUIRE_OK(fs.create_folder("db"));
  auto owner = std::make_optional(must(fs.lock("db", "somebody")));
  CHECK(server::HttpServer::start(env, "db", options).status().code() == Code::kLocked);
  CHECK_FALSE(RawClient(port).connected());
  owner.reset();
  CHECK(server::HttpServer::start(env, "db", options).ok());
}

TEST_CASE("stop waits for running requests, ends waiting ones, and closes the database") {
  ServerWorld world;
  world.create_docs();
  RawClient idle(world.port);
  idle.send(world.get_text("/v1/health"));
  CHECK(idle.read().status == 200);
  RawClient half(world.port);
  half.send("POST /v1/collections HTTP/1.1\r\nHost: " + world.host + "\r\nContent-Type: application/json\r\nContent-Length: 500\r\n\r\n{");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  std::future<Status> stopping = std::async(std::launch::async, [&] { return world.server->stop(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  half.send(" ");
  const Reply reply = half.read();
  CHECK(reply.status == 429);
  REQUIRE_OK(stopping.get());
  CHECK(idle.closed());
  CHECK_FALSE(RawClient(world.port).connected());
  REQUIRE_OK(world.server->stop());  // a second stop does nothing
  // The folder is free again, and the clean end left nothing to replay.
  const auto reopened = must(Database::open(world.env, "db", manual_options()));
  CHECK(reopened->stats().collections.contains("docs"));
}

TEST_CASE("stop ends a purge that waits, and its client learns that it is not complete") {
  ServerWorld world;
  world.create_docs();
  // Nobody runs the steps of this database, so the purge never ends by itself.
  RawClient waiting(world.port);
  waiting.send(world.post_text("/v1/admin/purge", R"({"wait": true})"));
  while (json::parse(world.get("/v1/stats").body).at("purge") == nullptr) std::this_thread::yield();
  const auto start = std::chrono::steady_clock::now();
  REQUIRE_OK(world.server->stop());
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
  const Reply reply = waiting.read();
  CHECK(reply.status == 500);
  CHECK(reply.code() == "outcome_unknown");
}
