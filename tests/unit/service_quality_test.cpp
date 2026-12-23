// The quality report, the time limit of a search, and the end of long calls.
#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "service/calls.h"
#include "service/quality.h"
#include "unit/service_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

SearchResponse with_scores(const std::vector<float>& scores) {
  SearchResponse response;
  for (const float score : scores) response.hits.push_back({{}, score, score, {}});
  return response;
}

// 200 rows on a circle, so every row has a different best neighbour.
void create_circle(World& world, int rows) {
  world.ask_text("collections/create", R"({"name": "c", "vectors": {"v": {"dim": 2, "metric": "cosine"}}})");
  json list = json::array();
  for (int i = 0; i < rows; ++i) list.push_back({{"id", std::to_string(i)}, {"vector", {std::cos(i * 0.01), std::sin(i * 0.01)}}});
  if (rows > 0) world.ask("rows/put", {{"collection", "c"}, {"rows", list}});
}

// Every look at this clock takes 20 seconds.
class SlowClock final : public Clock {
 public:
  uint64_t wall_ms() override { return now_ += 20'000; }
  uint64_t steady_ms() override { return now_ += 20'000; }

 private:
  std::atomic<uint64_t> now_{1'800'000'000'000};
};

// Each look at this clock takes 100 ms.
class StepClock final : public Clock {
 public:
  uint64_t wall_ms() override { return now_ += 100; }
  uint64_t steady_ms() override { return now_ += 100; }

 private:
  std::atomic<uint64_t> now_{1'800'000'000'000};
};

// Whoever asks for the time waits while the gate is closed.
class GateClock final : public Clock {
 public:
  uint64_t wall_ms() override { return 1'800'000'000'000; }
  uint64_t steady_ms() override {
    ++waiting;
    while (closed) std::this_thread::yield();
    --waiting;
    return 1000;
  }
  std::atomic<bool> closed = false;
  std::atomic<int> waiting = 0;
};

}  // namespace

TEST_CASE("a row is correct if its score reaches the last true score") {
  const SearchResponse truth = with_scores({0.9F, 0.8F, 0.8F, 0.7F});
  CHECK(service::recall_of(with_scores({0.9F, 0.8F, 0.8F, 0.7F}), truth) == 1.0);
  CHECK(service::recall_of(with_scores({0.9F, 0.8F, 0.7F, 0.6F}), truth) == 0.75);
  CHECK(service::recall_of(with_scores({0.9F}), truth) == 0.25);
  CHECK(service::recall_of(with_scores({}), truth) == 0.0);
}

TEST_CASE("the Wilson range has the values of the textbook") {
  // Known values, for example from R: prop.test(80, 100, correct = FALSE).
  const service::Range many = service::wilson_95(0.8, 100);
  CHECK(many.low == doctest::Approx(0.7112).epsilon(0.0002));
  CHECK(many.high == doctest::Approx(0.8666).epsilon(0.0002));
  // All correct does not prove that all are always correct.
  const service::Range perfect = service::wilson_95(1.0, 10);
  CHECK(perfect.low == doctest::Approx(0.7225).epsilon(0.0002));
  CHECK(perfect.high == doctest::Approx(1.0));
  CHECK(service::wilson_95(0.0, 10).low == 0.0);
}

TEST_CASE("the lowest 5 percent") {
  std::vector<double> recalls;
  for (int i = 100; i > 0; --i) recalls.push_back(i / 100.0);
  CHECK(service::lowest_5_percent(recalls) == 0.05);
  CHECK(service::lowest_5_percent({0.5}) == 0.5);
  CHECK(service::lowest_5_percent({0.9, 0.5}) == 0.5);
}

TEST_CASE("API 7: a quality report on stored rows and on own queries") {
  World world;
  create_circle(world, 200);
  const json report = world.ask("quality", {{"collection", "c"}, {"samples", 100}, {"k", 10}});
  CHECK(report.at("recall") == 1.0);
  CHECK(report.at("range")[0].get<double>() == doctest::Approx(0.963).epsilon(0.001));
  CHECK(report.at("range")[1].get<double>() == doctest::Approx(1.0));
  CHECK(report.at("sample_size") == 100);
  CHECK(report.at("enough_data") == true);
  CHECK(report.at("graph_searches") == 0);
  CHECK(report.at("queries_from") == "stored_rows");
  CHECK(world.ask_text("quality", R"({"collection": "c"})").at("sample_size") == 100);

  const json own = world.ask("quality", {{"collection", "c"}, {"queries", {{0.1, 0.2}, {1, 0}}}, {"k", 10}});
  CHECK(own.at("sample_size") == 2);
  CHECK(own.at("enough_data") == false);
  CHECK(own.at("queries_from") == "request");
}

TEST_CASE("a quality report with fewer rows than samples, and with none") {
  World world;
  create_circle(world, 7);
  CHECK(world.ask("quality", {{"collection", "c"}, {"samples", 100}}).at("sample_size") == 7);
  world.ask("rows/delete", {{"collection", "c"}, {"ids", {"0", "1", "2", "3", "4", "5", "6"}}});
  world.ask("rows/put", {{"collection", "c"}, {"rows", {{{"id", "a row without a vector"}}}}});
  const json empty = world.ask("quality", {{"collection", "c"}, {"samples", 100}});
  CHECK(empty.at("sample_size") == 0);
  CHECK(empty.at("recall") == nullptr);
  CHECK(empty.at("enough_data") == false);
}

TEST_CASE("a quality report on another vector field") {
  World world;
  create_circle(world, 20);
  world.ask_text("collections/fields", R"({"collection": "c", "add_vector": {"name": "v2", "dim": 3, "metric": "dot"}})");
  world.ask_text("rows/set", R"({"collection": "c", "rows": [{"id": "1", "vectors": {"v2": [1, 2, 3]}}, {"id": "2", "vectors": {"v2": [3, 2, 1]}}]})");
  CHECK(world.ask_text("quality", R"({"collection": "c"})").at("field") == "v");
  const json report = world.ask_text("quality", R"({"collection": "c", "field": "v2"})");
  CHECK(report.at("field") == "v2");
  CHECK(report.at("sample_size") == 2);  // two rows have this field
  CHECK(world.ask_text("quality", R"({"collection": "c", "field": "v2", "queries": [[1, 0, 0]]})").at("sample_size") == 1);
  // A typing mistake must not look like a field that no row has.
  CHECK(world.code_text("quality", R"({"collection": "c", "field": "v3"})") == "not_found");
  CHECK(world.code_text("quality", R"({"collection": "c", "field": ""})") == "not_found");
}

TEST_CASE("what a quality report refuses") {
  World world;
  create_circle(world, 3);
  const auto code = [&](const char* body) { return world.code_text("quality", body); };
  CHECK(code(R"({"collection": "c", "samples": 0})") == "invalid_argument");
  CHECK(code(R"({"collection": "c", "samples": 10001})") == "too_large");
  CHECK(code(R"({"collection": "c", "queries": []})") == "invalid_argument");
  CHECK(code(R"({"collection": "c", "queries": ["x"]})") == "invalid_argument");
  CHECK(code(R"({"collection": "c", "queries": [[1, 0], [1]]})") == "invalid_argument");
  CHECK(code(R"({"collection": "c", "queries": [[1, 0]], "samples": 5})") == "invalid_argument");
  CHECK(code(R"({"collection": "c", "k": 0})") == "invalid_argument");
  CHECK(code(R"({"collection": "nope"})") == "not_found");
  world.ask("collections/create", {{"name", "text_only"}, {"text", {"body"}}});
  CHECK(code(R"({"collection": "text_only"})") == "invalid_argument");
}

TEST_CASE("the report compares real graph searches") {
  Options options = manual_options();
  options.graph_min_rows = 1000;
  World world(options);
  create_circle(world, 3000);
  world.ask("admin/flush");
  world.ask("admin/merge");
  while (!world.db->possible_steps().empty()) REQUIRE_OK(world.db->run_step(world.db->possible_steps().front()));
  const json report = world.ask("quality", {{"collection", "c"}, {"samples", 100}});
  CHECK(report.at("graph_searches") == 100);
  CHECK(report.at("recall").get<double>() > 0.9);
}

TEST_CASE("a search without a time limit has the default limit") {
  SimFs fs(1);
  SlowClock clock;
  SimRandom random(1);
  Env env{fs, clock, random};
  service::Service service(clock, must(Database::open(env, "db", manual_options())));
  REQUIRE(service.call("collections/create", R"({"name": "c", "text": ["body"]})").ok());
  REQUIRE(service.call("rows/put", R"({"collection": "c", "rows": [{"id": "a", "text": "x"}]})").ok());
  const auto stopped = [&](const char* rest) {
    const service::Answer answer = service.call("search", std::string(R"({"collection": "c", "text": "x")") + rest + "}");
    REQUIRE_MESSAGE(answer.ok(), answer.json);
    return json::parse(answer.json).at("stopped_early").get<bool>();
  };
  CHECK(stopped(""));
  CHECK_FALSE(stopped(R"(, "time_limit_ms": 4000000000)"));
}

TEST_CASE("a report ends at its time limit and says so") {
  SimFs fs(1);
  StepClock clock;
  SimRandom random(1);
  Env env{fs, clock, random};
  service::Service service(clock, must(Database::open(env, "db", manual_options())));
  const auto ask = [&](const std::string& name, const std::string& body) {
    const service::Answer answer = service.call(name, body);
    REQUIRE_MESSAGE(answer.ok(), answer.json);
    return json::parse(answer.json);
  };
  ask("collections/create", R"({"name": "c", "vectors": {"v": {"dim": 2, "metric": "dot"}}})");
  json rows = json::array();
  for (int i = 0; i < 300; ++i) rows.push_back({{"id", std::to_string(i)}, {"vector", {i, 1}}});
  ask("rows/put", json{{"collection", "c"}, {"rows", rows}}.dump());

  const json all = ask("quality", R"({"collection": "c", "samples": 200, "time_limit_ms": 4000000000})");
  CHECK(all.at("sample_size") == 200);
  CHECK(all.at("stopped_early") == false);
  // The clock goes on by 100 ms at each look, so the default of 30 s ends after at most 300 looks.
  const json by_default = ask("quality", R"({"collection": "c", "samples": 200})");
  CHECK(by_default.at("sample_size") > 0);
  CHECK(by_default.at("sample_size") < 200);
  CHECK(by_default.at("stopped_early") == true);
  json queries = json::array();
  for (int i = 0; i < 200; ++i) queries.push_back({i, 1});
  const json own = ask("quality", json{{"collection", "c"}, {"queries", queries}, {"time_limit_ms", 2000}}.dump());
  CHECK(own.at("sample_size") < 20);
  CHECK(own.at("stopped_early") == true);
  const json none = ask("quality", R"({"collection": "c", "time_limit_ms": 1})");
  CHECK(none.at("sample_size") == 0);
  CHECK(none.at("recall") == nullptr);
  CHECK(json::parse(service.call("quality", R"({"collection": "c", "time_limit_ms": 0})").json).at("error").at("code") == "invalid_argument");
}

TEST_CASE("at most two reports run at once") {
  SimFs fs(1);
  GateClock clock;
  SimRandom random(1);
  Env env{fs, clock, random};
  service::Service service(clock, must(Database::open(env, "db", manual_options())));
  REQUIRE(service.call("collections/create", R"({"name": "c", "vectors": {"v": {"dim": 2, "metric": "dot"}}})").ok());
  REQUIRE(service.call("rows/put", R"({"collection": "c", "rows": [{"id": "a", "vector": [1, 2]}]})").ok());
  const auto report = [&] { return service.call("quality", R"({"collection": "c"})"); };
  clock.closed = true;
  std::vector<std::future<service::Answer>> running;
  for (int i = 0; i < 2; ++i) running.push_back(std::async(std::launch::async, report));
  while (clock.waiting < 2) std::this_thread::yield();

  std::future<service::Answer> third = std::async(std::launch::async, report);
  const bool answered = third.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  CHECK(answered);
  if (answered) {
    const service::Answer refused = third.get();
    CHECK(refused.http_status == 429);
    CHECK(refused.json.find("resource_exhausted") != std::string::npos);
  }
  clock.closed = false;
  for (auto& one : running) CHECK(one.get().ok());
  for (int i = 0; i < 5; ++i) CHECK(report().ok());                                                     // the places are free again
  for (int i = 0; i < 5; ++i) CHECK_FALSE(service.call("quality", R"({"collection": "nope"})").ok());  // also after an error
  CHECK(report().ok());
}

TEST_CASE("stop() ends a report") {
  World world;
  create_circle(world, 200);
  world.service->stop();
  CHECK(world.code("quality", {{"collection", "c"}}) == "resource_exhausted");
  CHECK(world.code("quality", {{"collection", "c"}, {"queries", {{1, 0}}}}) == "resource_exhausted");
  world.ask("stats");  // short calls still work
}

TEST_CASE("the wait for a purge ends when it is done, when it cannot finish, and when the program stops") {
  service::Stopper stopper;
  Stats stats;
  stats.purged_seq = 4;
  int looks = 0;
  const auto purging = [&] {
    if (++looks == 3) stats.purged_seq = 5;
    return stats;
  };
  CHECK(service::wait_until_purged(purging, 5, stopper).ok());
  CHECK(looks == 3);

  stats.read_only = true;
  stats.read_only_reason = "a sync failed";
  CHECK(service::wait_until_purged([&] { return stats; }, 6, stopper).code() == Code::kReadOnly);

  stats.read_only = false;
  std::future<Status> waiting = std::async(std::launch::async, [&] { return service::wait_until_purged([&] { return stats; }, 6, stopper); });
  CHECK(waiting.wait_for(std::chrono::milliseconds(60)) == std::future_status::timeout);
  stopper.stop();
  CHECK(waiting.get().code() == Code::kOutcomeUnknown);
}

TEST_CASE("at most four purges wait at once, and the next one does not start") {
  service::Stopper stopper;
  std::atomic<uint64_t> purged = 0;
  std::atomic<int> started = 0;
  const auto start = [&]() -> Result<uint64_t> { return ++started, uint64_t{7}; };
  const auto stats = [&] {
    Stats now;
    now.purged_seq = purged;
    return now;
  };
  std::vector<std::future<service::CallResult>> waiting;
  for (int i = 0; i < 4; ++i) waiting.push_back(std::async(std::launch::async, [&] { return service::purge_with(start, stats, true, stopper); }));
  while (started < 4) std::this_thread::yield();

  std::future<service::CallResult> fifth = std::async(std::launch::async, [&] { return service::purge_with(start, stats, true, stopper); });
  const bool answered = fifth.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  CHECK(answered);
  if (answered) {
    const Status refused = fifth.get().status();
    CHECK(refused.code() == Code::kResourceExhausted);
    CHECK(refused.message().find("ask GET /v1/stats") != std::string::npos);
    CHECK(started == 4);
  }
  CHECK(service::purge_with(start, stats, false, stopper).value() == R"({"target_seq":7})");  // it does not wait

  purged = 7;
  for (auto& one : waiting) CHECK(one.get().ok());
  CHECK(service::purge_with(start, stats, true, stopper).ok());  // the places are free again
  const auto broken = []() -> Result<uint64_t> { return invalid("no"); };
  for (int i = 0; i < 9; ++i) CHECK_CODE(service::purge_with(broken, stats, true, stopper).status(), Code::kInvalidArgument);
}

TEST_CASE("API 7: purge gives its target, and waits if the user wants it") {
  Options options = manual_options();
  options.manual = false;
  World world(options);
  create_circle(world, 3);
  world.ask("rows/delete", {{"collection", "c"}, {"ids", {"0"}}});
  CHECK(world.ask("admin/purge", {{"wait", false}}).at("target_seq") == 3);
  CHECK(world.ask("admin/purge", {{"wait", true}}).at("target_seq") == 3);
  CHECK(world.ask("stats").at("purged_seq").get<uint64_t>() >= 3);
}
