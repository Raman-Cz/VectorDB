// Every example of docs/API.md sections 2 to 7, in the order of the file.
#include <random>

#include "unit/service_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

// All keys of `wanted` are in `answer` with equal values. The answer may have more keys.
void check_has(const json& answer, const json& wanted) {
  for (const auto& [key, value] : wanted.items()) {
    CAPTURE(key);
    REQUIRE_MESSAGE(answer.contains(key), answer.dump());
    CHECK_MESSAGE(answer.at(key) == value, answer.dump());
  }
}

constexpr const char* kPutExample = R"({"collection": "docs",
 "rows": [{"id": "a",
           "vectors": {"v1": [0.1, 0.2]},
           "text": {"body": "hello"},
           "metadata": {"tenant": "t1", "year": 2026}}],
 "durability": "disk"})";

}  // namespace

TEST_CASE("API 2: create, show, list and drop a collection") {
  World world;
  const json example = json::parse(R"({"name": "docs",
 "vectors": {"v1": {"dim": 384, "metric": "cosine", "model": "my-model-1"}},
 "default_vector": "v1",
 "text": ["body"],
 "fields": {"tenant": "string", "year": "int"}})");
  check_has(world.ask("collections/create", example), {{"name", "docs"}, {"seq", 1}});
  const json shown = world.ask("collections/show", {{"collection", "docs"}});
  CHECK(shown == example);
  CHECK(world.ask("collections/list") == json{{"collections", {example}}});
  check_has(world.ask("collections/drop", {{"collection", "docs"}}), {{"name", "docs"}, {"seq", 2}});
  CHECK(world.ask("collections/list") == json{{"collections", json::array()}});
}

TEST_CASE("API 2: the shown collection creates the same collection again") {
  World world;
  const json spec = json::parse(R"({"name": "many",
    "vectors": {"a": {"dim": 1, "metric": "dot"}, "b": {"dim": 8192, "metric": "l2", "model": "m"}},
    "default_vector": "b", "text": ["x", "y"],
    "fields": {"b": "bool", "f": "float", "i": "int", "s": "string"}})");
  world.ask("collections/create", spec);
  const json shown = world.ask("collections/show", {{"collection", "many"}});
  CHECK(shown == spec);
  world.ask("collections/drop", {{"collection", "many"}});
  world.ask("collections/create", shown);
  CHECK(world.ask("collections/show", {{"collection", "many"}}) == spec);
}

TEST_CASE("API 2: the smallest collection has only a name") {
  World world;
  world.ask("collections/create", {{"name", "bare"}});
  const json shown = world.ask("collections/show", {{"collection", "bare"}});
  CHECK(shown == json::parse(R"({"name": "bare", "vectors": {}, "text": [], "fields": {}})"));
}

TEST_CASE("API 2: change fields, one action at a time") {
  World world;
  world.create_docs();
  const auto change = [&](const char* action) {
    json body = json::parse(action);
    body["collection"] = "docs";
    return body;
  };
  check_has(world.ask("collections/fields", change(R"({"add_vector": {"name": "v2", "dim": 1024, "metric": "cosine", "model": "my-model-2"}})")),
            {{"name", "docs"}, {"seq", 2}});
  world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}}}}});
  const json refused = world.error("collections/fields", change(R"({"default_vector": "v2"})"));
  CHECK(refused.at("code") == "invalid_argument");
  CHECK(refused.at("message").get<std::string>().starts_with("1 row"));
  world.ask("collections/fields", change(R"({"default_vector": "v2", "force": true})"));
  world.ask("collections/fields", change(R"({"drop_vector": "v1"})"));
  world.ask("collections/fields", change(R"({"add_text": "title"})"));
  world.ask("collections/fields", change(R"({"add_field": {"name": "lang", "type": "string"}})"));
  CHECK(world.code("collections/fields", change(R"({"drop_vector": "v2"})")) == "invalid_argument");
  CHECK(world.code("collections/fields", change(R"({"add_text": "a", "drop_vector": "v2"})")) == "invalid_argument");
  CHECK(world.code("collections/fields", change("{}")) == "invalid_argument");
  CHECK(world.ask("collections/show", {{"collection", "docs"}}) == json::parse(R"({"name": "docs",
    "vectors": {"v2": {"dim": 1024, "metric": "cosine", "model": "my-model-2"}}, "default_vector": "v2",
    "text": ["body", "title"], "fields": {"tenant": "string", "year": "int", "lang": "string"}})"));
}

TEST_CASE("API 3: put, and its short forms") {
  World world;
  world.create_docs();
  check_has(world.ask_text("rows/put", kPutExample),
            {{"seq", 2}, {"epoch", world.epoch()}, {"durability", "disk"}, {"inserted", 1}, {"replaced", 0}});
  world.ask_text("rows/put", R"({"collection": "docs", "durability": "os",
                                 "rows": [{"id": "b", "vector": [0.1, 0.2], "text": "hello",
                                           "metadata": {"tenant": "t1", "year": 2026}}]})");
  const json rows = world.ask("rows/get", {{"collection", "docs"}, {"ids", {"a", "b"}}}).at("rows");
  CHECK(rows[0].at("vectors") == rows[1].at("vectors"));
  CHECK(rows[0].at("text") == json{{"body", "hello"}});
  CHECK(rows[0].at("text") == rows[1].at("text"));
  CHECK(rows[0].at("metadata") == rows[1].at("metadata"));
  // The row keeps the unit vector, because the metric is cosine.
  CHECK(rows[0].at("vectors").at("v1")[0].get<double>() == doctest::Approx(0.4472136));
}

TEST_CASE("API 3: put replaces the whole row, and the last of two equal ids wins") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  const json answer = world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"text", "one"}}, {{"id", "a"}, {"text", "two"}}}}});
  check_has(answer, {{"inserted", 0}, {"replaced", 1}});
  const json row = world.ask("rows/get", {{"collection", "docs"}, {"ids", {"a"}}}).at("rows")[0];
  CHECK(row == json::parse(R"({"id": "a", "vectors": {}, "text": {"body": "two"}, "metadata": {}})"));
}

TEST_CASE("API 3: set changes the named parts, and null removes") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  const auto row = [&] { return world.ask("rows/get", {{"collection", "docs"}, {"ids", {"a"}}}).at("rows")[0]; };
  check_has(world.ask_text("rows/set", R"({"collection": "docs", "rows": [
      {"id": "a", "metadata": {"year": null, "n": [null, 1]}}, {"id": "zz", "text": "x"}]})"),
            {{"seq", 3}, {"epoch", world.epoch()}, {"durability", "disk"}, {"changed", 1}, {"missing", {"zz"}}});
  CHECK(row().at("metadata") == json::parse(R"({"tenant": "t1", "n": [null, 1]})"));
  CHECK(row().at("text") == json{{"body", "hello"}});
  world.ask_text("rows/set", R"({"collection": "docs", "rows": [{"id": "a", "vectors": {"v1": null}, "text": {"body": null}}]})");
  CHECK(row().at("vectors") == json::object());
  CHECK(row().at("text") == json::object());
  // To store a null, use put.
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "metadata": {"year": null}}]})");
  CHECK(row().at("metadata") == json::parse(R"({"year": null})"));
}

TEST_CASE("API 3: a null short form never removes anything") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  for (const char* call : {"rows/set", "rows/put"}) {
    for (const char* part : {R"("vector": null)", R"("text": null)", R"("metadata": null)"}) {
      CHECK(world.code_text(call, std::string(R"({"collection": "docs", "rows": [{"id": "a", )") + part + "}]}") == "invalid_argument");
    }
  }
  CHECK(world.code_text("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "vectors": {"v1": null}}]})") == "invalid_argument");
  CHECK(world.ask("stats").at("seq") == 2);
}

TEST_CASE("API 3: delete by ids and by filter, with a dry run") {
  World world;
  world.create_docs();
  json rows = json::array();
  for (int i = 0; i < 40; ++i) rows.push_back({{"id", "r" + std::to_string(i)}, {"metadata", {{"tenant", i < 37 ? "t1" : "t2"}}}});
  world.ask("rows/put", {{"collection", "docs"}, {"rows", rows}});
  const json by_filter = json::parse(R"({"collection": "docs", "filter": {"eq": ["tenant", "t1"]}, "dry_run": true})");
  CHECK(world.ask("rows/delete", by_filter) == json{{"matching", 37}});
  check_has(world.ask("rows/delete", {{"collection", "docs"}, {"ids", {"r0", "r1", "none"}}}),
            {{"seq", 3}, {"epoch", world.epoch()}, {"durability", "disk"}, {"deleted", 2}});
  json really = by_filter;
  really["dry_run"] = false;
  check_has(world.ask("rows/delete", really), {{"deleted", 35}});
  CHECK(world.ask("stats").at("collections").at("docs").at("rows") == 3);
}

TEST_CASE("API 4: get gives rows and missing ids") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  const json answer = world.ask_text("rows/get", R"({"collection": "docs", "ids": ["a", "zz"], "include": ["vectors", "text", "metadata"]})");
  CHECK(answer.at("rows").size() == 1);
  check_has(answer, {{"missing", {"zz"}}, {"seq", 2}});
  const auto row_with = [&](const json& include) {
    return world.ask("rows/get", {{"collection", "docs"}, {"ids", {"a"}}, {"include", include}}).at("rows")[0];
  };
  CHECK(row_with(json::array()) == json{{"id", "a"}});
  CHECK(row_with({"text"}) == json::parse(R"({"id": "a", "text": {"body": "hello"}})"));
  CHECK(world.ask("rows/get", {{"collection", "docs"}, {"ids", {"a", "a"}}}).at("rows").size() == 2);
}

TEST_CASE("API 4: list pages in the order of ids") {
  World world;
  world.create_docs();
  for (const char* id : {"k", "b", "a", "z", "c"}) {
    world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", id}, {"text", id}, {"metadata", {{"tenant", "t1"}}}}}}});
  }
  world.ask_text("collections/fields", R"({"collection": "docs", "add_vector": {"name": "v2", "dim": 2, "metric": "dot"}})");
  const json page = world.ask_text("rows/list", R"({"collection": "docs", "filter": {"eq": ["tenant", "t1"]}, "missing_vector": "v2",
                                                    "limit": 2, "after": "a", "include": ["text"]})");
  CHECK(page.at("rows") == json::parse(R"([{"id": "b", "text": {"body": "b"}}, {"id": "c", "text": {"body": "c"}}])"));
  check_has(page, {{"next", "c"}, {"total", 5}, {"seq", 7}});
  const json last = world.ask("rows/list", {{"collection", "docs"}, {"after", "c"}});
  CHECK(last.at("rows") == json::parse(R"([{"id": "k"}, {"id": "z"}])"));
  CHECK(last.at("next") == nullptr);
}

TEST_CASE("API 5: a hybrid search and its answer") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [
      {"id": "a", "vector": [0.1, 0.2], "text": "error E1234 in the log", "metadata": {"tenant": "t1"}},
      {"id": "b", "text": "nothing", "metadata": {"tenant": "t1"}},
      {"id": "c", "vector": [0.1, 0.2], "text": "error E1234", "metadata": {"tenant": "t2"}}]})");
  const json answer = world.ask_text("search", R"({"collection": "docs", "vector": [0.1, 0.2], "vector_field": "v1",
 "text": "error E1234", "text_fields": ["body"],
 "k": 10, "filter": {"eq": ["tenant", "t1"]},
 "exact": false, "effort": 100, "time_limit_ms": 1000,
 "include": ["metadata"]})");
  check_has(answer, {{"returned", 1}, {"expected", 1}, {"exact", true}, {"method", "scan"}, {"stopped_early", false},
                     {"rows_without_vector", 1}, {"unknown_fields", json::array()}, {"seq", 2}});
  const json& hit = answer.at("results")[0];
  CHECK(hit.size() == 5);
  check_has(hit, {{"id", "a"}, {"metadata", {{"tenant", "t1"}}}});
  CHECK(hit.at("score").get<double>() == doctest::Approx(2.0 / 11));
  CHECK(hit.at("vector_score").get<double>() == doctest::Approx(1.0));
  CHECK(hit.at("text_score").get<double>() > 0);
}

TEST_CASE("API 5: a search by one side has only the score of this side") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  const json by_vector = world.ask_text("search", R"({"collection": "docs", "vector": [1, 0]})").at("results")[0];
  CHECK(by_vector.contains("vector_score"));
  CHECK_FALSE(by_vector.contains("text_score"));
  const json by_text = world.ask_text("search", R"({"collection": "docs", "text": "hello"})").at("results")[0];
  CHECK_FALSE(by_text.contains("vector_score"));
  CHECK(by_text.contains("text_score"));
  CHECK(world.ask_text("search", R"({"collection": "docs", "text": "hello", "filter": {"eq": ["tenent", 1]}})").at("unknown_fields") == json{"tenent"});
}

TEST_CASE("API 5: the score of a cosine is between -1 and 1") {
  World world;
  world.ask("collections/create", {{"name", "c"}, {"vectors", {{"v", {{"dim", 3}, {"metric", "cosine"}}}}}});
  std::mt19937_64 random(5);
  std::uniform_real_distribution<float> number(-1, 1);
  for (int i = 0; i < 300; ++i) {
    const std::vector<float> vector = {number(random), number(random), number(random)};
    world.ask("rows/put", {{"collection", "c"}, {"rows", {{{"id", "same"}, {"vector", vector}}, {{"id", "opposite"}, {"vector", {-vector[0], -vector[1], -vector[2]}}}}}});
    const json hits = world.ask("search", {{"collection", "c"}, {"vector", vector}}).at("results");
    CHECK(hits[0].at("score").get<double>() <= 1.0);
    CHECK(hits[1].at("score").get<double>() >= -1.0);
  }
}

TEST_CASE("API 6: every filter of the table, through JSON") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [
      {"id": "1", "metadata": {"tenant": "t1", "year": 2020, "tags": ["x", 1], "o": {"a": 1, "b": [2]}}},
      {"id": "2", "metadata": {"tenant": "t2", "year": 2021, "lang": "de", "nil": null}},
      {"id": "3", "metadata": {"year": 2022, "lang": "en", "yes": true, "f": 1.5}}]})");
  const auto matching = [&](const std::string& filter) {
    const json answer = world.ask_text("rows/list", R"({"collection": "docs", "filter": )" + filter + "}");
    std::string ids;
    for (const json& row : answer.at("rows")) ids += row.at("id").get<std::string>();
    return ids;
  };
  CHECK(matching(R"({"and": [{"eq": ["tenant", "t1"]}, {"gte": ["year", 2020]}, {"not": {"in": ["lang", ["de", "fr"]]}}]})") == "1");
  CHECK(matching(R"({"eq": ["tenant", "t2"]})") == "2");
  CHECK(matching(R"({"ne": ["tenant", "t2"]})") == "13");
  CHECK(matching(R"({"in": ["year", [2020, 2022.0]]})") == "13");
  CHECK(matching(R"({"lt": ["year", 2021]})") == "1");
  CHECK(matching(R"({"lte": ["year", 2021]})") == "12");
  CHECK(matching(R"({"gt": ["year", 2021]})") == "3");
  CHECK(matching(R"({"gte": ["year", 2021]})") == "23");
  CHECK(matching(R"({"exists": "nil"})") == "");
  CHECK(matching(R"({"eq": ["nil", null]})") == "2");
  CHECK(matching(R"({"exists": "lang"})") == "23");
  CHECK(matching(R"({"contains": ["tags", 1.0]})") == "1");
  CHECK(matching(R"({"or": [{"eq": ["yes", true]}, {"eq": ["tags", ["x", 1]]}]})") == "13");
  CHECK(matching(R"({"eq": ["o", {"b": [2], "a": 1}]})") == "1");
  CHECK(matching(R"({"eq": ["yes", 1]})") == "");
}

TEST_CASE("API 7: stats, health and flush") {
  World world;
  CHECK(world.ask("health") == json{{"state", "ready"}});
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  const json stats = world.ask("stats");
  check_has(stats, {{"state", "ready"}, {"seq", 2}, {"durable_seq", 2}, {"purged_seq", 0}, {"job_error", nullptr}, {"old_files", 0}});
  CHECK(stats.at("recovery") == json::parse(R"({"clean_end": true, "replayed_requests": 0, "dropped_bytes": 0, "removed_orphans": 0, "damaged_graphs": 0})"));
  CHECK(stats.at("memory").at("used").get<uint64_t>() > 0);
  CHECK(stats.at("memory").at("budget") == world.options.memory_budget);
  CHECK(stats.at("collections").at("docs") == json::parse(R"({"rows": 1, "deleted_rows": 0, "segments": 0, "graphs": 0,
                                                              "untrusted_graphs": 0, "rows_with_vector": {"v1": 1}})"));
  CHECK(world.ask("admin/flush") == json{{"seq", 2}});
  CHECK(world.ask("stats").at("collections").at("docs").at("segments") == 1);
}

TEST_CASE("API 7: the stats tell what the last open found") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  const uint64_t epoch = world.epoch();
  world.kill_and_open();
  const json stats = world.ask("stats");
  CHECK(world.epoch() > epoch);
  CHECK(stats.at("recovery").at("replayed_requests") == 2);
}

TEST_CASE("API 7: the stats tell which background work failed") {
  World world;
  world.create_docs();
  world.ask("admin/purge");
  world.ask("admin/flush");
  REQUIRE_OK(world.db->run_step(Step::kMergePublish));
  must(world.fs.create("db/00009999.seg"));  // a file that nobody owns stops the end of a purge
  CHECK_FALSE(world.db->run_step(Step::kMergePublish).ok());
  CHECK(world.ask("stats").at("job_error").get<std::string>().find("00009999.seg") != std::string::npos);
  CHECK(world.ask("health") == json{{"state", "ready"}});
}

TEST_CASE("API 7: merge answers at once") {
  World world;
  CHECK(world.ask("admin/merge") == json::object());
}

TEST_CASE("API 7: check says ok") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  world.ask("admin/flush");
  CHECK(world.ask("admin/check") == json{{"ok", true}});
}

TEST_CASE("API 7: a backup goes below its folder and opens like a database") {
  World world;
  CHECK(world.code("admin/backup", {{"name", "2026-12-22"}}) == "invalid_argument");  // no folder was named
  REQUIRE_OK(world.fs.create_folder("backups"));
  world.service.emplace(world.env, world.db, "backups");
  for (const char* name : {"", ".", "..", "../db", "a/b", "/tmp/x", "a.b"}) {
    CAPTURE(name);
    const json error = world.error("admin/backup", {{"name", name}});
    CHECK(error.at("code") == "invalid_argument");
    CHECK(error.at("message").get<std::string>().starts_with("the name of a backup"));
  }
  world.create_docs();
  world.ask_text("rows/put", kPutExample);
  CHECK(world.ask("admin/backup", {{"name", "copy"}}) == json::parse(R"({"name": "copy", "folder": "backups/copy"})"));
  const auto copy = must(Database::open(world.env, "backups/copy", world.options));
  CHECK(copy->stats().collections.at("docs").rows == 1);
}
