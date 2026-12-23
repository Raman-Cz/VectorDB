// Each allocation of the server fails once, one after the other. The server must go on.
// The database runs without its own threads here. They have their own tests.
#include <chrono>

#include "unit/service_failing_new.h"
#include "unit/server_test_client.h"

using namespace vw;
using namespace vw::test;

namespace {

struct Example {
  const char* method;
  const char* path;
  const char* body;
  int step;  // the test lets every allocation number 1, 1 + step, ... fail
  bool writes = false;
};
constexpr Example kExamples[] = {
    {"POST", "/v1/collections/docs/rows/put", R"({"rows": [{"id": "a", "vector": [1, 2], "text": "hello"}]})", 1, true},
    {"POST", "/v1/collections/docs/search", R"({"text": "hello", "vector": [1, 2], "include": ["text"]})", 1},
    {"GET", "/v1/nothing", "", 1},
    {"GET", "/", "", 1},
    {"GET", "/v1/health", "", 3},
    {"GET", "/v1/stats", "", 5},
    {"GET", "/v1/collections", "", 5},
    {"GET", "/v1/collections/docs", "", 5},
    {"POST", "/v1/collections/docs/rows/set", R"({"rows": [{"id": "a", "metadata": {"tenant": "t"}}]})", 5, true},
    {"POST", "/v1/collections/docs/rows/delete", R"({"ids": ["nobody"]})", 5, true},
    {"POST", "/v1/collections/docs/rows/get", R"({"ids": ["a"]})", 5},
    {"POST", "/v1/collections/docs/rows/list", "{}", 5},
    {"POST", "/v1/collections/docs/quality", R"({"samples": 1})", 11},
    {"POST", "/v1/collections/docs/fields", R"({"add_text": "title"})", 11, true},
    {"POST", "/v1/admin/flush", "{}", 11},
    {"POST", "/v1/admin/check", "{}", 11},
};

std::unique_ptr<ServerWorld> new_world() {
  server::ServerOptions options;
  options.dashboard = true;
  auto world = std::make_unique<ServerWorld>(options);
  world->create_docs();
  REQUIRE(world->post(kExamples[0].path, kExamples[0].body).status == 200);
  return world;
}

}  // namespace

TEST_CASE("the server survives when any of its allocations fails") {
  std::unique_ptr<ServerWorld> world = new_world();
  int failures = 0;
  int lost_answers = 0;
  for (const Example& request : kExamples) {
    CAPTURE(std::string(request.path));
    for (int number = 1;; number += request.step) {
      CAPTURE(number);
      const std::string text = request.method == std::string("GET") ? world->get_text(request.path) : world->post_text(request.path, request.body);
      Reply reply;
      bool failed = false;
      {
        RawClient client(world->port);
        REQUIRE(client.connected());
        const auto start = std::chrono::steady_clock::now();
        const FailingNew armed(number, FailIn::kOtherThreads);
        client.send(text);
        reply = client.read();
        failed = FailingNew::has_failed();
        // No client may wait for its own time limit of 20 s, because then the server has forgotten it.
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(15));
      }
      if (!failed) break;
      ++failures;
      // Without memory for an answer, the server can only close the connection.
      if (reply.status == 0) ++lost_answers;
      const int without_failure = request.path == std::string("/v1/nothing") ? 404 : 200;
      CHECK((reply.status == 0 || reply.status == without_failure || reply.status == 429 || reply.status == 500 || reply.status == 503));
      // Only a write can have an unknown outcome: the log may have it, although its answer failed.
      if (reply.status == 500) CHECK_MESSAGE((reply.code() == "internal" || (request.writes && reply.code() == "outcome_unknown")), reply.body);
      // Without memory in the middle of a publish, the engine stops writing.
      if (reply.status == 503) CHECK_MESSAGE((reply.code() == "read_only" && request.path == std::string("/v1/admin/flush")), reply.body);
      const Reply health = world->get("/v1/health");
      REQUIRE(health.status == 200);
      // A write runs its commit in the thread of its caller here (manual mode). After a failure in the
      // middle of it, the state of the engine is not complete, so each failed write needs a new one.
      if (health.body != R"({"state":"ready"})" || (request.method == std::string("POST") && reply.status != 200)) world = new_world();
    }
  }
  MESSAGE(failures, " failed allocations, ", lost_answers, " requests without an answer");
  CHECK(failures > 200);
}
