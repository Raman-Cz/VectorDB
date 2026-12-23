// Answers that could be wrong without an error: what was asked must be what was done.
#include <algorithm>
#include <cmath>

#include "service/json.h"
#include "unit/engine_test_threaded.h"
#include "unit/service_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

json row(int i) { return {{"id", std::to_string(i)}, {"vector", {std::cos(i * 0.01), std::sin(i * 0.01)}}}; }

// 3,000 rows in a segment with a graph.
struct GraphWorld : World {
  GraphWorld() : World(small_graphs()) {
    ask_text("collections/create", R"({"name": "c", "vectors": {"v": {"dim": 2, "metric": "cosine"}}})");
    json rows = json::array();
    for (int i = 0; i < 3000; ++i) rows.push_back(row(i));
    ask("rows/put", {{"collection", "c"}, {"rows", rows}});
    ask("admin/flush");
    ask("admin/merge");
    while (!db->possible_steps().empty()) REQUIRE_OK(db->run_step(db->possible_steps().front()));
    REQUIRE(ask("stats").at("collections").at("c").at("graphs") == 1);
  }
  static Options small_graphs() {
    Options options = manual_options();
    options.graph_min_rows = 1000;
    return options;
  }
};

}  // namespace

TEST_CASE("`durable_seq` does not count a write that only the system has") {
  World world;
  world.create_docs();
  const json on_disk = world.ask_text("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "metadata": {"year": 1}}, {"id": "b"}]})");
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [{"id": "c"}], "durability": "os"})");
  const json stats = world.ask("stats");
  CHECK(stats.at("durable_seq") == on_disk.at("seq"));
  CHECK(stats.at("seq") == on_disk.at("seq").get<uint64_t>() + 1);
}

TEST_CASE("a delete has the durability that the request names, by ids and by filter") {
  for (const char* what : {R"("ids": ["a"])", R"("filter": {"eq": ["year", 1]})"}) {
    CAPTURE(what);
    World world;
    world.create_docs();
    const json put = world.ask_text("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "metadata": {"year": 1}}, {"id": "b"}]})");
    const json deleted = world.ask_text("rows/delete", std::string(R"({"collection": "docs", "durability": "os", )") + what + "}");
    CHECK(deleted.at("deleted") == 1);
    CHECK(deleted.at("durability") == "os");
    CHECK(world.ask("stats").at("durable_seq") == put.at("seq"));
    const json again = world.ask_text("rows/delete", R"({"collection": "docs", "ids": ["b"]})");
    CHECK(again.at("durability") == "disk");
    CHECK(world.ask("stats").at("durable_seq") == again.at("seq"));
  }
}

TEST_CASE("a text search looks only into the fields that the request names") {
  World world;
  world.ask_text("collections/create", R"({"name": "c", "text": ["title", "body"]})");
  world.ask_text("rows/put", R"({"collection": "c", "rows": [{"id": "in-title", "text": {"title": "needle", "body": "hay"}},
                                                             {"id": "in-body", "text": {"title": "hay", "body": "needle"}}]})");
  const auto found = [&](const std::string& fields) {
    const json answer = world.ask_text("search", R"({"collection": "c", "text": "needle")" + fields + "}");
    std::vector<std::string> ids;
    for (const json& hit : answer.at("results")) ids.push_back(hit.at("id"));
    std::ranges::sort(ids);
    return ids;
  };
  CHECK(found(R"(, "text_fields": ["title"])") == std::vector<std::string>{"in-title"});
  CHECK(found(R"(, "text_fields": ["body"])") == std::vector<std::string>{"in-body"});
  CHECK(found("") == std::vector<std::string>{"in-body", "in-title"});
}

TEST_CASE("`method` and `exact` tell how the search ran") {
  GraphWorld world;
  const json query = {{"collection", "c"}, {"vector", {1, 0}}};
  const auto check_answer = [&](json body, const char* method, bool exact) {
    body.update(query);
    const json answer = world.ask("search", body);
    CHECK(answer.at("method") == method);
    CHECK(answer.at("exact") == exact);
  };
  check_answer(json::object(), "graph", false);
  check_answer({{"exact", true}}, "scan", true);
  world.ask("rows/put", {{"collection", "c"}, {"rows", {row(3001)}}});  // this row is only in memory
  check_answer(json::object(), "mixed", false);
  check_answer({{"exact", true}}, "scan", true);
  // A mixed search also uses the graph, so the report must count it.
  CHECK(world.ask("quality", {{"collection", "c"}, {"samples", 20}}).at("graph_searches") == 20);
}

TEST_CASE("a quality report compares with as many true hits as it asked for") {
  World world;
  world.ask_text("collections/create", R"({"name": "c", "vectors": {"v": {"dim": 2, "metric": "cosine"}}})");
  json rows = json::array();
  for (int i = 0; i < 100; ++i) rows.push_back(row(i));
  world.ask("rows/put", {{"collection", "c"}, {"rows", rows}});
  // Without a graph, both searches compare every row.
  for (const int k : {1, 3, 50}) {
    const json report = world.ask("quality", {{"collection", "c"}, {"k", k}});
    CHECK(report.at("k") == k);
    CHECK(report.at("recall") == 1.0);
  }
}

TEST_CASE("the keys of an object count in the memory of a request") {
  // The values alone are below the limit. The keys need more than they do.
  std::string text = "{";
  for (int i = 0; i < 1'200'000; ++i) text += '"' + std::to_string(i) + "\":0,";
  text.back() = '}';
  std::optional<uint64_t> bad_row;
  CHECK_CODE(service::parse_json(text, bad_row).status(), Code::kTooLarge);
}

TEST_CASE("a check of an open database names the damaged file") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "text": "a text that will change"}]})");
  world.ask("admin/flush");
  CHECK(world.ask("admin/check") == json{{"ok", true}});
  const std::string name = world.files_like(".seg").at(0);
  const Bytes content = *world.fs.content("db/" + name);
  const size_t at = as_text(content).find("a text that will");
  REQUIRE(at != std::string_view::npos);
  REQUIRE(world.fs.flip_bit("db/" + name, at * 8));
  const service::Answer answer = world.service->call("admin/check", "{}");
  CHECK(answer.http_status == 500);
  const json error = json::parse(answer.json).at("error");
  CHECK(error.at("code") == "damaged");
  CHECK_MESSAGE(error.at("message").get<std::string>().find(name) != std::string::npos, answer.json);
}

TEST_CASE("a check without memory for its last part says that the files are good") {
  World world;
  world.create_docs();
  json rows = json::array();
  for (int i = 0; i < 10'000; ++i) rows.push_back({{"id", std::to_string(i)}, {"vector", {i, 1}}});
  world.ask("rows/put", {{"collection", "docs"}, {"rows", rows}});
  world.ask("admin/flush");
  world.options.memory_budget = kSmallestBudget;  // the check needs 8 bytes for each row
  world.kill_and_open();
  const service::Answer answer = world.service->call("admin/check", "{}");
  CHECK(answer.http_status == 429);
  const json error = json::parse(answer.json).at("error");
  CHECK(error.at("code") == "resource_exhausted");
  CHECK_MESSAGE(error.at("message").get<std::string>().find("every file is good, but the search for ids that are visible twice was left out") != std::string::npos,
                answer.json);
}

TEST_CASE("a purge with `wait` answers when the rows are gone, and never before") {
  Threaded machine(threaded(uint64_t{1} << 30));
  service::Service service(machine.env, machine.db);
  const auto ask = [&](const char* call, const char* body) {
    const service::Answer answer = service.call(call, body);
    REQUIRE_MESSAGE(answer.ok(), answer.json);
    return json::parse(answer.json);
  };
  ask("collections/create", R"({"name": "c", "text": ["body"]})");
  ask("rows/put", R"({"collection": "c", "rows": [{"id": "a", "text": "secret"}, {"id": "b"}]})");
  ask("admin/flush", "{}");
  ask("rows/delete", R"({"collection": "c", "ids": ["a"]})");
  const json purged = ask("admin/purge", R"({"wait": true})");
  CHECK(ask("stats", "{}").at("purged_seq") >= purged.at("target_seq"));
}

TEST_CASE("a purge that waits is not a success if the program stops") {
  World world;
  world.create_docs();
  world.service->stop();
  CHECK(world.code_text("admin/purge", R"({"wait": true})") == "outcome_unknown");
}
