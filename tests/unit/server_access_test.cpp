// Who may talk to the server (docs/API.md section 9), with raw requests.
#include <algorithm>
#include <chrono>

#include "server/access.h"
#include "unit/server_test_client.h"

using namespace vw;
using namespace vw::test;

namespace {

// A POST that would create a collection, with the given lines in place of the normal headers.
std::string create_with(const std::string& headers) {
  const std::string body = R"({"name": "stolen"})";
  return "POST /v1/collections HTTP/1.1\r\n" + headers + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}
constexpr const char* kJson = "Content-Type: application/json\r\n";

}  // namespace

TEST_CASE("only our own names are a valid Host, for reads and for writes") {
  const ServerWorld world;
  const std::string port = std::to_string(world.port);
  const auto get_status = [&](const std::string& host) { return world.raw("GET /v1/stats HTTP/1.1\r\nHost: " + host + "\r\n\r\n").status; };
  for (const std::string name : {"127.0.0.1", "localhost", "[::1]", "LOCALHOST", "LocalHost"}) {
    CAPTURE(name);
    CHECK(get_status(name + ":" + port) == 200);
  }
  for (const std::string& host : {"localhost.evil.com:" + port, "evil.com:" + port, "localhost:" + std::to_string(world.port + 1), std::string("localhost"),
                                 std::string("127.0.0.1"), "127.0.0.1.:" + port, "localhost.:" + port, "127.1:" + port, "2130706433:" + port,
                                 "0.0.0.0:" + port, "::1:" + port, "[::ffff:127.0.0.1]:" + port, "localhost:0" + port, "user@localhost:" + port,
                                 "localhost:" + port + ".evil.com", "127.0.0.2:" + port, std::string("")}) {
    CAPTURE(host);
    const Reply read = world.raw("GET /v1/stats HTTP/1.1\r\nHost: " + host + "\r\n\r\n");
    CHECK((read.status == 403 || read.status == 400));
    CHECK_FALSE(read.code().empty());
    const Reply write = world.raw(create_with("Host: " + host + "\r\n" + kJson));
    CHECK((write.status == 403 || write.status == 400));
  }
  CHECK(world.raw("GET /v1/stats HTTP/1.1\r\nHost: evil.com:" + port + "\r\n\r\n").code() == "forbidden");
  CHECK(world.server->database().stats().seq == 0);
}

TEST_CASE("no Host and two Hosts are refused, also in HTTP/1.0") {
  const ServerWorld world;
  const std::string good = "Host: " + world.host + "\r\n";
  const Reply no_host = world.raw("GET /v1/stats HTTP/1.1\r\n\r\n");
  CHECK(no_host.status == 400);
  CHECK_MESSAGE(no_host.body.find("exactly one Host header, at most 100 headers, and at most 8192 bytes") != std::string::npos, no_host.body);
  CHECK(world.raw("GET /v1/stats HTTP/1.1\r\n" + good + good + "\r\n").status == 400);
  CHECK(world.raw("GET /v1/stats HTTP/1.1\r\n" + good + "Host: evil.com\r\n\r\n").status == 400);
  CHECK(world.raw("GET /v1/stats HTTP/1.0\r\n\r\n").status == 403);
  CHECK(world.raw("GET /v1/stats HTTP/1.0\r\n" + good + "\r\n").status == 200);
  CHECK(world.raw("GET /v1/stats HTTP/1.0\r\nHost: evil.com\r\n\r\n").status == 403);
  // The name in the first line does not replace the header.
  CHECK(world.raw("GET http://" + world.host + "/v1/stats HTTP/1.1\r\nHost: evil.com\r\n\r\n").status != 200);
  CHECK(world.raw("GET /v1/stats HTTP/1.1\r\nHOST: " + world.host + "\r\n\r\n").status == 200);
}

TEST_CASE("no other program can share the port and take a part of the requests") {
  const ServerWorld world;
  const int other = ::socket(AF_INET, SOCK_STREAM, 0);
  const int on = 1;
  ::setsockopt(other, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
  ::setsockopt(other, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  const sockaddr_in address = local_address(world.port);
  CHECK(::bind(other, as_sockaddr(address), sizeof address) != 0);
  ::close(other);
}

TEST_CASE("a page of another origin is refused before its body is read") {
  const ServerWorld world;
  const std::string head = "Host: " + world.host + "\r\n" + kJson;
  const std::string port = std::to_string(world.port);
  for (const std::string& origin : {std::string("https://evil.com"), std::string("null"), std::string(""), "https://localhost:" + port,
                                   "http://localhost.evil.com:" + port, std::string("http://localhost"), "http://localhost:" + port + "/",
                                   "http://localhost:" + std::to_string(world.port + 1), "file://localhost:" + port, "http:/localhost:" + port}) {
    CAPTURE(origin);
    const Reply reply = world.raw(create_with(head + "Origin: " + origin + "\r\n"));
    CHECK(reply.status == 403);
    CHECK(reply.code() == "forbidden");
    CHECK(world.get("/v1/stats", "Origin: " + origin + "\r\n").status == 403);
  }
  CHECK(world.raw(create_with(head + "Origin: http://" + world.host + "\r\nOrigin: https://evil.com\r\n")).status == 403);
  // Without the dashboard, the server has no page, so nobody can come from it.
  const std::string ours = "Origin: http://" + world.host + "\r\n";
  CHECK(world.raw(create_with(head + ours)).status == 403);
  CHECK(world.raw(create_with(head + ours + "Sec-Fetch-Site: same-origin\r\n")).status == 403);
  CHECK(world.get("/v1/stats", ours + "Sec-Fetch-Site: same-origin\r\n").status == 403);
  CHECK(world.server->database().stats().seq == 0);
  CHECK(world.raw(create_with(head)).status == 200);
}

TEST_CASE("Sec-Fetch-Site of another site is refused") {
  const ServerWorld world;
  for (const char* site : {"cross-site", "same-site", "Cross-Site", "", "something-new", "same-origin"}) {
    CAPTURE(site);
    const Reply reply = world.get("/v1/stats", "Sec-Fetch-Site: " + std::string(site) + "\r\n");
    CHECK(reply.status == 403);
    CHECK(reply.code() == "forbidden");
  }
  CHECK(world.get("/v1/stats", "Sec-Fetch-Site: none\r\nSec-Fetch-Site: cross-site\r\n").status == 403);
  CHECK(world.get("/v1/stats", "Sec-Fetch-Site: none\r\n").status == 200);
}

TEST_CASE("a write needs the content type application/json") {
  const ServerWorld world;
  const std::string host = "Host: " + world.host + "\r\n";
  for (const char* type : {"", "Content-Type: text/plain\r\n", "Content-Type: application/x-www-form-urlencoded\r\n",
                           "Content-Type: multipart/form-data; boundary=x\r\n", "Content-Type: application/jsonp\r\n",
                           "Content-Type: text/plain; application/json\r\n", "Content-Type:\r\n",
                           "Content-Type: application/json\r\nContent-Type: text/plain\r\n"}) {
    CAPTURE(type);
    const Reply reply = world.raw(create_with(host + type));
    CHECK(reply.status == 415);
    CHECK(reply.code() == "unsupported_media_type");
  }
  CHECK(world.server->database().stats().seq == 0);
  CHECK(world.raw(create_with(host + "content-type: Application/JSON ; charset=utf-8\r\n")).status == 200);
  // A DELETE without a body needs no type, because a web form cannot send a DELETE.
  CHECK(world.raw("DELETE /v1/collections/stolen HTTP/1.1\r\n" + host + "Content-Length: 2\r\n\r\n{}").status == 415);
  CHECK(world.raw("DELETE /v1/collections/stolen HTTP/1.1\r\n" + host + "\r\n").status == 200);
}

TEST_CASE("no answer ever has a CORS header") {
  const ServerWorld world;
  const std::string ask = "Origin: https://evil.com\r\nAccess-Control-Request-Method: POST\r\n\r\n";
  const std::string ours = "Origin: http://" + world.host + "\r\nAccess-Control-Request-Method: POST\r\n\r\n";
  for (const std::string& text : {"OPTIONS /v1/collections HTTP/1.1\r\nHost: " + world.host + "\r\n" + ask,
                                  "OPTIONS /v1/collections HTTP/1.1\r\nHost: " + world.host + "\r\n" + ours,
                                  "OPTIONS * HTTP/1.1\r\nHost: " + world.host + "\r\n\r\n", world.get_text("/v1/stats"), world.get_text("/nothing")}) {
    const Reply reply = world.raw(text);
    CHECK(reply.status > 0);
    if (text.starts_with("OPTIONS")) CHECK(reply.status >= 400);
    for (const auto& [name, value] : reply.headers) CHECK_FALSE(name.starts_with("access-control-"));
  }
  const Reply stats = world.get("/v1/stats");
  CHECK(stats.headers.at("x-content-type-options") == "nosniff");
  CHECK(stats.headers.at("cache-control") == "no-store");
  CHECK(stats.headers.at("content-type") == "application/json");
}

TEST_CASE("with a key, every call except health needs it") {
  server::ServerOptions options;
  options.api_key = "s3cret-Key-of-20-letters";
  const ServerWorld world(options);
  CHECK(world.get("/v1/health").status == 200);
  for (const char* header : {"", "Authorization: Bearer s3cret-Key-of-20-lette\r\n", "Authorization: Bearer s3cret-Key-of-20-letters1\r\n", "Authorization: Bearer S3cret-Key-of-20-letters\r\n",
                             "Authorization: Bearer \r\n", "Authorization: Bearer\r\n", "Authorization: s3cret-Key-of-20-letters\r\n", "Authorization: Basic s3cret-Key-of-20-letters\r\n",
                             "Authorization: Bearer s3cret-Key-of-20-letters\r\nAuthorization: Bearer s3cret-Key-of-20-letters\r\n", "X-Api-Key: s3cret-Key-of-20-letters\r\n",
                             "Authorization: Bearer  s3cret-Key-of-20-letters\r\n", "Authorization: Bearer s3cret-Key-of-20-letters, x\r\n"}) {
    CAPTURE(header);
    const Reply reply = world.get("/v1/stats", header);
    CHECK(reply.status == 401);
    CHECK(reply.code() == "unauthorized");
    CHECK(reply.headers.at("www-authenticate") == "Bearer");
    CHECK(world.post("/v1/collections", R"({"name": "x"})", header).status == 401);
    CHECK(world.get("/v1/nothing", header).status == 401);  // a stranger does not learn which paths exist
  }
  for (const char* path : {"/v1/health/", "/v1/health/../stats", "/v1//health", "/v1/Health"}) CHECK(world.get(path).status == 401);
  CHECK(world.get("/v1/stats", "Authorization: Bearer s3cret-Key-of-20-letters\r\n").status == 200);
  CHECK(world.get("/v1/stats", "authorization: bearer s3cret-Key-of-20-letters\r\n").status == 200);
  // The other rules come first, also with the right key.
  CHECK(world.get("/v1/health", "Origin: https://evil.com\r\n").status == 403);
  CHECK(world.get("/v1/stats", "Origin: https://evil.com\r\nAuthorization: Bearer s3cret-Key-of-20-letters\r\n").status == 403);
}

TEST_CASE("a key that no header can carry is refused at the start") {
  SimFs fs(1);
  SimClock clock;
  SimRandom random(1);
  Env env{fs, clock, random};
  const std::string good(server::kShortestKey, 'k');
  for (const std::string& key : {good + " ", good + " b", good + "\nb", good + "schl\xc3\xbcssel", good + "\t", std::string("k"),
                                 std::string(server::kShortestKey - 1, 'k'), std::string(server::kLongestKey + 1, 'k')}) {
    CAPTURE(key.substr(0, 40));
    server::ServerOptions options;
    options.port = 0;
    options.api_key = key;
    CHECK(server::HttpServer::start(env, "db", options).status().code() == Code::kInvalidArgument);
  }
  CHECK(fs.operations() == 0);
}

TEST_CASE("the shortest and the longest key work in a request") {
  for (const size_t length : {server::kShortestKey, server::kLongestKey}) {
    server::ServerOptions options;
    options.api_key = std::string(length, 'k');
    const ServerWorld world(options);
    CHECK(world.get("/v1/stats", "Authorization: Bearer " + options.api_key + "\r\n").status == 200);
    CHECK(world.get("/v1/stats", "Authorization: Bearer " + options.api_key.substr(1) + "\r\n").status == 401);
  }
}

TEST_CASE("the key guards every method and every path") {
  server::ServerOptions options;
  options.api_key = "s3cret-Key-of-20-letters";
  const ServerWorld world(options);
  for (const char* path : {"/v1/stats", "/v1/collections/docs", "/", "/index.html", "/v2/stats", "/health", "/v1"}) {
    for (const char* method : {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"}) {
      CAPTURE(path);
      CAPTURE(method);
      RawClient client(world.port);
      client.send(std::string(method) + " " + path + " HTTP/1.1\r\nHost: " + world.host + "\r\n\r\n");
      CHECK(client.read(method != std::string("HEAD")).status == 401);
    }
  }
}

TEST_CASE("only on port 80, a Host without a port is ours") {
  const auto status = [](uint16_t port, const std::string& host) {
    const auto refusal = server::AccessRules(port, "", false).check({{host}, {}, {}, {}}, {.key = true, .only_reads = true});
    return refusal ? refusal->http_status : 200;
  };
  for (const std::string name : {"127.0.0.1", "localhost", "[::1]"}) {
    CHECK(status(80, name) == 200);  // a browser leaves out the port 80
    CHECK(status(80, name + ":80") == 200);
    CHECK(status(7431, name) == 403);
  }
  CHECK(status(80, "evil.com") == 403);
}

TEST_CASE("the time to compare a key does not show how many letters are right") {
  CHECK(server::same_secret("abc", "abc"));
  CHECK_FALSE(server::same_secret("abd", "abc"));
  CHECK_FALSE(server::same_secret("abcabc", "abc"));
  CHECK_FALSE(server::same_secret("", "abc"));
  CHECK_FALSE(server::same_secret("abc", ""));

  // The best of many measurements has the least noise from other programs.
  const std::string secret(1 << 20, 'k');
  std::string wrong_at_start = secret;
  std::string wrong_at_end = secret;
  wrong_at_start.front() = 'x';
  wrong_at_end.back() = 'x';
  const auto time_of = [&](const std::string& given) {
    const auto start = std::chrono::steady_clock::now();
    CHECK_FALSE(server::same_secret(given, secret));
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  };
  double start_wrong = 1e9;
  double end_wrong = 1e9;
  for (int i = 0; i < 30; ++i) {
    start_wrong = std::min(start_wrong, time_of(wrong_at_start));
    end_wrong = std::min(end_wrong, time_of(wrong_at_end));
  }
  // A comparison that stops early is about 100,000 times faster for the first key.
  CHECK(start_wrong / end_wrong > 0.1);
  CHECK(start_wrong / end_wrong < 10.0);
}
