// What the service refuses: every error code that a call can give, unknown keys, wrong types, limits.
#include "unit/service_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

// The smallest correct body of each call. A body for a call that changes something is complete, so
// an unknown key in it is the only fault.
json smallest_body(const std::string& name) {
  if (name == "collections/create") return {{"name", "new"}};
  if (name == "collections/fields") return {{"collection", "docs"}, {"add_text", "title"}};
  if (name == "rows/put" || name == "rows/set") return {{"collection", "docs"}, {"rows", {{{"id", "a"}}}}};
  if (name == "rows/delete" || name == "rows/get") return {{"collection", "docs"}, {"ids", {"a"}}};
  if (name == "search") return {{"collection", "docs"}, {"text", "hello"}};
  if (name.starts_with("rows/") || name == "quality" || name == "collections/show" || name == "collections/drop") {
    return {{"collection", "docs"}};
  }
  if (name == "admin/backup") return {{"name", "x"}};
  return json::object();
}

json row_body(const std::string& row) { return json::parse(R"({"collection": "docs", "rows": [)" + row + "]}"); }

}  // namespace

TEST_CASE("every call refuses an unknown key, and then nothing has changed") {
  World world;
  world.create_docs();
  world.ask("rows/put", row_body(R"({"id": "a", "text": "hello"})"));
  const std::vector<std::string> names = service::Service::call_names();
  CHECK(names.size() == 19);
  for (const std::string& name : names) {
    CAPTURE(name);
    json body = smallest_body(name);
    body["kk"] = 1;
    const json error = world.error(name, body);
    CHECK(error.at("code") == "invalid_argument");
    CHECK(error.at("message").get<std::string>().find("'kk'") != std::string::npos);
  }
  const json stats = world.ask("stats");
  CHECK(stats.at("seq") == 2);
  CHECK(stats.at("flushed_seq") == 0);
}

TEST_CASE("every inner object refuses an unknown key") {
  World world;
  world.create_docs();
  CHECK(world.code("rows/put", row_body(R"({"id": "a", "metdata": {}})")) == "invalid_argument");
  CHECK(world.code("rows/set", row_body(R"({"id": "a", "texts": {}})")) == "invalid_argument");
  CHECK(world.code_text("collections/create", R"({"name": "x", "vectors": {"v": {"dim": 1, "metric": "l2", "size": 1}}})") == "invalid_argument");
  CHECK(world.code_text("collections/fields", R"({"collection": "docs", "add_vector": {"name": "v", "dim": 1, "metric": "l2", "x": 1}})") == "invalid_argument");
  CHECK(world.code_text("collections/fields", R"({"collection": "docs", "add_field": {"name": "v", "type": "int", "x": 1}})") == "invalid_argument");
  CHECK(world.code_text("rows/list", R"({"collection": "docs", "filter": {"eq": ["year", 1], "ne": ["year", 2]}})") == "invalid_argument");
}

TEST_CASE("each code that the engine gives reaches the user with its HTTP number") {
  World world;
  world.create_docs();
  const auto status = [&](std::string_view name, const json& body) { return world.service->call(name, body.dump()).http_status; };
  CHECK(world.code("rows/get", {{"collection", "docs"}}) == "invalid_argument");
  CHECK(status("rows/get", {{"collection", "docs"}}) == 400);
  CHECK(world.code("rows/get", {{"collection", "nope"}, {"ids", {"a"}}}) == "not_found");
  CHECK(status("rows/get", {{"collection", "nope"}, {"ids", {"a"}}}) == 404);
  CHECK(world.code("collections/create", {{"name", "docs"}}) == "already_exists");
  CHECK(status("collections/create", {{"name", "docs"}}) == 409);
  CHECK(world.code("search", {{"collection", "docs"}, {"text", "x"}, {"k", 1001}}) == "too_large");
  CHECK(status("search", {{"collection", "docs"}, {"text", "x"}, {"k", 1001}}) == 413);
}

TEST_CASE("a full disk is resource_exhausted, and a failed sync is outcome_unknown and then read_only") {
  World world;
  world.create_docs();
  const json put = row_body(R"({"id": "a"})");
  world.fs.set_capacity(1 << 20);
  world.options.min_free_disk = 2 << 20;
  world.kill_and_open();
  CHECK(world.code("rows/put", put) == "resource_exhausted");
  CHECK(world.service->call("rows/put", put.dump()).http_status == 429);

  world.options.min_free_disk = 0;
  world.kill_and_open();
  world.fs.fail_sync_at(world.fs.operations() + 2);  // the write of the group, and then its sync
  const service::Answer unknown = world.service->call("rows/put", put.dump());
  CHECK(json::parse(unknown.json).at("error").at("code") == "outcome_unknown");
  CHECK(unknown.http_status == 500);
  const service::Answer refused = world.service->call("rows/put", put.dump());
  CHECK(json::parse(refused.json).at("error").at("code") == "read_only");
  CHECK(refused.http_status == 503);
  CHECK(world.ask("health") == json{{"state", "read_only"}});
  CHECK(world.ask("stats").at("reason").get<std::string>() != "");
  world.ask("rows/list", {{"collection", "docs"}});  // reads still work
}

TEST_CASE("stored damage is damaged") {
  World world;
  world.create_docs();
  world.ask("rows/put", row_body(R"({"id": "a", "text": "a text that will be damaged on the disk"})"));
  world.ask("admin/flush");
  // The engine reads texts from the file when somebody asks for them.
  const std::string file = "db/" + world.files_like(".seg").at(0);
  const Bytes content = *world.fs.content(file);
  const std::string_view text = as_text(content);
  const size_t at = text.find("a text that will");
  REQUIRE(at != std::string_view::npos);
  REQUIRE(world.fs.flip_bit(file, at * 8));
  const service::Answer answer = world.service->call("rows/get", R"({"collection": "docs", "ids": ["a"]})");
  CHECK(json::parse(answer.json).at("error").at("code") == "damaged");
  CHECK(answer.http_status == 500);
}

TEST_CASE("a disk that cannot read is io_error") {
  World world;
  world.create_docs();
  world.ask("rows/put", row_body(R"({"id": "a", "text": "hello"})"));
  world.ask("admin/flush");
  world.fs.fail_read_at(world.fs.reads() + 1);
  const service::Answer answer = world.service->call("rows/get", R"({"collection": "docs", "ids": ["a"]})");
  CHECK(json::parse(answer.json).at("error").at("code") == "io_error");
  CHECK(answer.http_status == 500);
}

TEST_CASE("locked and internal have a name and a number") {
  CHECK(service::http_status(Code::kLocked) == 500);
  CHECK(service::http_status(Code::kInternal) == 500);
  CHECK(json::parse(service::error_json("locked", "text \"x\"", 7)) ==
        json::parse(R"({"error": {"code": "locked", "message": "text \"x\"", "row": 7}})"));
}

TEST_CASE("the answer names the wrong row") {
  World world;
  world.create_docs();
  const auto row_of = [&](const char* call, const std::string& rows) -> json {
    return world.error(call, row_body(rows)).value("row", json());
  };
  // The service finds these.
  CHECK(row_of("rows/put", R"({"id": "a"}, {"id": 7})") == 1);
  CHECK(row_of("rows/put", R"({"id": "a"}, {"id": "b"}, {})") == 2);
  CHECK(row_of("rows/put", R"({"id": "a"}, {"id": ""})") == 1);
  CHECK(row_of("rows/put", R"({"id": "a"}, {"id": "b\u0007"})") == 1);
  CHECK(row_of("rows/put", R"({"id": "a"}, 5)") == 1);
  CHECK(row_of("rows/set", R"({"id": "a"}, {"id": "b", "vectors": {"v1": "x"}})") == 1);
  // The engine finds these.
  CHECK(row_of("rows/put", R"({"id": "a"}, {"id": "b"}, {"id": "c", "vector": [1, 2, 3]})") == 2);
  CHECK(row_of("rows/put", R"({"id": "a"}, {"id": "b", "metadata": {"year": "x"}})") == 1);
  CHECK(row_of("rows/put", R"({"id": "a"}, {"id": "b", "text": {"title": "x"}})") == 1);
  CHECK(row_of("rows/set", R"({"id": "a"}, {"id": "b", "vector": [0, 0]})") == 1);
  // One id is the start of the other one.
  CHECK(row_of("rows/put", R"({"id": "b"}, {"id": "b: vector 'v1'", "vector": [1]})") == 1);
  // Two rows have this id. Nobody can say which one is wrong, so the answer does not guess.
  CHECK(row_of("rows/put", R"({"id": "b"}, {"id": "b", "vector": [1]})") == nullptr);
  CHECK(world.ask("stats").at("seq") == 1);
}

TEST_CASE("the wrong size of a vector: which row, which field, how many numbers") {
  World world;
  world.create_docs();
  const json error = world.error("rows/put", row_body(R"({"id": "a"}, {"id": "b"}, {"id": "c", "vectors": {"v1": [1]}})"));
  CHECK(error.at("code") == "invalid_argument");
  CHECK(error.at("row") == 2);
  const std::string message = error.at("message");
  CHECK(message.find("'v1'") != std::string::npos);
  CHECK(message.find("1 numbers") != std::string::npos);
  CHECK(message.find("needs 2") != std::string::npos);
}

TEST_CASE("a value of a wrong type is an error in every place") {
  World world;
  world.create_docs();
  const auto wrong = [&](const char* call, const char* body) {
    CAPTURE(call);
    CAPTURE(body);
    CHECK(world.code_text(call, body) == "invalid_argument");
  };
  wrong("stats", "[]");
  wrong("stats", "null");
  wrong("rows/get", R"({"collection": 1, "ids": []})");
  wrong("rows/get", R"({"collection": "docs", "ids": "a"})");
  wrong("rows/get", R"({"collection": "docs", "ids": [1]})");
  wrong("rows/get", R"({"collection": "docs", "ids": ["a"], "include": ["texts"]})");
  wrong("rows/get", R"({"collection": "docs", "ids": ["a"], "include": "text"})");
  wrong("rows/put", R"({"collection": "docs", "rows": {}})");
  wrong("rows/put", R"({"collection": "docs"})");
  wrong("rows/put", R"({"collection": "docs", "rows": [], "durability": "none"})");
  wrong("rows/put", R"({"collection": "docs", "rows": [], "durability": null})");
  wrong("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "vector": "x"}]})");
  wrong("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "vectors": [1]}]})");
  wrong("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "vector": [1, 1], "vectors": {"v1": [1, 1]}}]})");
  wrong("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "text": 1}]})");
  wrong("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "text": {"body": 1}}]})");
  wrong("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "metadata": []}]})");
  wrong("rows/set", R"({"collection": "docs", "rows": [{"id": "a", "metadata": []}]})");
  wrong("rows/delete", R"({"collection": "docs"})");
  wrong("rows/delete", R"({"collection": "docs", "filter": {}})");
  wrong("rows/delete", R"({"collection": "docs", "filter": null})");
  wrong("rows/delete", R"({"collection": "docs", "ids": ["a"], "filter": {"eq": ["year", 1]}})");
  wrong("rows/delete", R"({"collection": "docs", "ids": ["a"], "dry_run": 1})");
  wrong("rows/list", R"({"collection": "docs", "limit": 0})");
  wrong("rows/list", R"({"collection": "docs", "limit": 1.0})");
  wrong("rows/list", R"({"collection": "docs", "limit": true})");
  wrong("search", R"({"collection": "docs"})");
  wrong("search", R"({"collection": "docs", "text": "x", "k": 0})");
  wrong("search", R"({"collection": "docs", "text": "x", "effort": 9})");
  wrong("search", R"({"collection": "docs", "text": "x", "effort": 4097})");
  wrong("search", R"({"collection": "docs", "text": "x", "time_limit_ms": 0})");
  wrong("search", R"({"collection": "docs", "text": "x", "time_limit_ms": -1})");
  wrong("search", R"({"collection": "docs", "text": "x", "exact": "yes"})");
  wrong("search", R"({"collection": "docs", "text": "x", "text_fields": []})");
  wrong("search", R"({"collection": "docs", "text": "?!"})");
  wrong("search", R"({"collection": "docs", "vector": [1]})");
  wrong("collections/create", R"({"name": "a b"})");
  wrong("collections/create", R"({"name": "x", "default_vector": ""})");
  wrong("collections/create", R"({"name": "x", "vectors": {"v": {"dim": 0, "metric": "dot"}}})");
  wrong("collections/create", R"({"name": "x", "vectors": {"v": {"dim": 1, "metric": "euclid"}}})");
  wrong("collections/create", R"({"name": "x", "vectors": {"v": {"dim": 1}}})");
  wrong("collections/create", R"({"name": "x", "vectors": {"v": {"metric": "dot"}}})");
  wrong("collections/create", R"({"name": "x", "vectors": {"v": [1]}})");
  wrong("collections/create", R"({"name": "x", "vectors": []})");
  wrong("collections/create", R"({"name": "x", "text": "body"})");
  wrong("collections/create", R"({"name": "x", "fields": {"a": "date"}})");
  wrong("collections/create", R"({"name": "x", "fields": {"a": 1}})");
  wrong("collections/create", R"({"name": "x", "fields": ["a"]})");
  CHECK(world.ask("stats").at("seq") == 1);
}

TEST_CASE("a wrong filter is an error") {
  World world;
  world.create_docs();
  for (const char* filter : {"[]", "1", "{}", R"({"eq": "x"})", R"({"eq": ["year"]})", R"({"eq": ["year", 1, 2]})", R"({"eq": [1, "year"]})",
                             R"({"like": ["year", 1]})", R"({"and": []})", R"({"or": []})", R"({"and": {}})", R"({"not": []})",
                             R"({"in": ["year", []]})", R"({"in": ["year", 1]})", R"({"exists": ["year"]})", R"({"exists": 1})",
                             R"({"EQ": ["year", 1]})"}) {
    CAPTURE(filter);
    CHECK(world.code_text("rows/list", std::string(R"({"collection": "docs", "filter": )") + filter + "}") == "invalid_argument");
  }
}

TEST_CASE("a dry run by ids deletes nothing") {
  World world;
  world.create_docs();
  world.ask("rows/put", row_body(R"({"id": "a"})"));
  CHECK(world.code("rows/delete", {{"collection", "docs"}, {"ids", {"a"}}, {"dry_run", true}}) == "invalid_argument");
  CHECK(world.ask("rows/list", {{"collection", "docs"}}).at("total") == 1);
}

TEST_CASE("an empty name is no name for the default") {
  World world;
  world.create_docs();
  world.ask("rows/put", row_body(R"({"id": "a", "vector": [1, 0]})"));
  CHECK(world.code("rows/list", {{"collection", "docs"}, {"missing_vector", ""}}) == "not_found");
  CHECK(world.code_text("search", R"({"collection": "docs", "vector": [1, 0], "vector_field": ""})") == "not_found");
  CHECK(world.code("collections/fields", {{"collection", "docs"}, {"default_vector", ""}}) == "not_found");
}

TEST_CASE("a list names the fields of its filter that nobody knows") {
  World world;
  world.create_docs();
  world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"metadata", {{"tenant", "t1"}, {"extra", nullptr}}}}}}});
  const auto unknown = [&](const json& filter) { return world.ask("rows/list", {{"collection", "docs"}, {"filter", filter}}).at("unknown_fields"); };
  CHECK(unknown({{"eq", {"tenent", "t1"}}}) == json{"tenent"});
  CHECK(unknown({{"not", {{"eq", {"tenent", "t1"}}}}}) == json{"tenent"});  // here the typo lists every row
  CHECK(unknown({{"eq", {"year", 1}}}) == json::array());                   // declared, although no row has it
  CHECK(unknown({{"exists", "extra"}}) == json::array());                   // not declared, but a row has it
  CHECK(world.ask("rows/list", {{"collection", "docs"}}).at("unknown_fields") == json::array());
}

TEST_CASE("a delete filter knows declared fields only") {
  World world;
  world.create_docs();
  for (const bool dry_run : {true, false}) {
    CHECK(world.code("rows/delete", {{"collection", "docs"}, {"filter", {{"eq", {"tennant", "t1"}}}}, {"dry_run", dry_run}}) == "not_found");
  }
}

TEST_CASE("numbers above every limit do not wrap around") {
  World world;
  world.create_docs();
  constexpr int64_t kWrapsToTen = (int64_t{1} << 32) + 10;
  CHECK(world.code("search", {{"collection", "docs"}, {"text", "x"}, {"k", kWrapsToTen}}) == "too_large");
  CHECK(world.code("search", {{"collection", "docs"}, {"text", "x"}, {"k", kWrapsToTen - (int64_t{1} << 33)}}) == "invalid_argument");
  CHECK(world.code("search", {{"collection", "docs"}, {"text", "x"}, {"effort", kWrapsToTen}}) == "invalid_argument");
  CHECK(world.code("rows/list", {{"collection", "docs"}, {"limit", kWrapsToTen}}) == "too_large");
  CHECK(world.code("collections/create", {{"name", "x"}, {"vectors", {{"v", {{"dim", kWrapsToTen}, {"metric", "dot"}}}}}}) == "too_large");
}

TEST_CASE("each limit of the contract is too_large") {
  World world;
  world.create_docs();
  json rows = json::array();
  json ids = json::array();
  for (int i = 0; i <= 10'000; ++i) {
    rows.push_back({{"id", std::to_string(i)}});
    ids.push_back(std::to_string(i));
  }
  CHECK(world.code("rows/put", {{"collection", "docs"}, {"rows", rows}}) == "too_large");
  CHECK(world.code("rows/get", {{"collection", "docs"}, {"ids", ids}}) == "too_large");
  CHECK(world.code("rows/delete", {{"collection", "docs"}, {"ids", ids}}) == "too_large");
  CHECK(world.code("rows/put", {{"collection", "docs"}, {"rows", {{{"id", std::string(513, 'a')}}}}}) == "too_large");
  CHECK(world.code("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"text", std::string((4 << 20) + 1, 'a')}}}}}) == "too_large");
  CHECK(world.code("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"metadata", {{"m", std::string(1 << 20, 'a')}}}}}}}) == "too_large");
  json deep = 1;
  for (int i = 0; i < 16; ++i) deep = json::array({deep});
  CHECK(world.code("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"metadata", {{"m", deep}}}}}}}) == "too_large");
  json filter = {{"exists", "year"}};
  for (int i = 0; i < 16; ++i) filter = {{"not", filter}};
  CHECK(world.code("rows/list", {{"collection", "docs"}, {"filter", filter}}) == "too_large");
  CHECK(world.code_text("rows/put", std::string((64 << 20) + 1, ' ')) == "too_large");
  CHECK(world.ask("stats").at("seq") == 1);
}

TEST_CASE("the deepest legal filter passes the limit of the parser") {
  World world;
  world.create_docs();
  json value = 1;
  for (int i = 0; i < 15; ++i) value = json::array({value});
  json filter = {{"eq", {"tags", value}}};
  for (int i = 0; i < 15; ++i) filter = {{"and", {filter}}};
  world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"metadata", {{"tags", value}}}}}}});
  CHECK(world.ask("rows/list", {{"collection", "docs"}, {"filter", filter}}).at("total") == 1);
}

TEST_CASE("an unknown call and a missing collection are errors") {
  World world;
  CHECK(world.code("rows/putt", json::object()) == "not_found");
  CHECK(world.code("", json::object()) == "not_found");
  CHECK(world.code("search", {{"text", "x"}}) == "invalid_argument");
}

TEST_CASE("a collection from the HTTP path replaces the one in the body") {
  World world;
  world.create_docs();
  const auto call = [&](const char* body) { return world.service->call("rows/list", body, "docs"); };
  CHECK(call("{}").http_status == 200);
  CHECK(call("").http_status == 200);
  CHECK(call(R"({"collection": "docs"})").http_status == 400);
  CHECK(world.service->call("rows/list", "{}", "nope").http_status == 404);
}

TEST_CASE("after a close, every call is an error, and none shows an empty database") {
  World world;
  world.create_docs();
  world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}}}}});
  REQUIRE_OK(world.db->close());
  // A list without rows, a "no such collection" or "ready" would each be a wrong answer.
  const std::map<std::string, json> bodies = {
      {"collections/create", {{"name", "more"}}},
      {"collections/fields", {{"add_text", "more"}}},
      {"rows/put", {{"rows", {{{"id", "b"}}}}}},
      {"rows/set", {{"rows", {{{"id", "a"}, {"metadata", {{"tenant", "x"}}}}}}}},
      {"rows/delete", {{"ids", {"a"}}}},
      {"rows/get", {{"ids", {"a"}}}},
      {"search", {{"vector", {1, 2}}}},
      {"admin/backup", {{"name", "copy"}}},
  };
  world.service.emplace(world.env, world.db, "backups");
  for (const std::string& name : service::Service::call_names()) {
    CAPTURE(name);
    json body = bodies.contains(name) ? bodies.at(name) : json::object();
    const bool of_collection = name.starts_with("rows/") || name == "search" || name == "quality" ||
                               (name.starts_with("collections/") && name != "collections/list" && name != "collections/create");
    if (of_collection) body["collection"] = "docs";
    const json error = world.error(name, body);
    CHECK(error.at("code") == "invalid_argument");
    CHECK(error.at("message") == "the database is closed");
  }
}
