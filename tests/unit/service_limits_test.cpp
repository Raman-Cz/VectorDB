// The size of answers, and the first line of an export.
#include "service/calls.h"
#include "unit/service_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr size_t kMiB = size_t{1} << 20;

std::string number_id(int i) { return (i < 10 ? "r0" : "r") + std::to_string(i); }

// Rows "r00", "r01", ... with a text of 1 MiB, in one segment.
void put_large_rows(World& world, int rows) {
  world.create_docs();
  const std::string text = "word " + std::string(kMiB, 'a');
  for (int i = 0; i < rows; ++i) world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", number_id(i)}, {"text", text}}}}});
  world.ask("admin/flush");
}

// The number of file reads for one of these rows.
uint64_t reads_of_one(World& world) {
  const uint64_t before = world.fs.reads();
  world.ask("rows/get", {{"collection", "docs"}, {"ids", {"r00"}}});
  const uint64_t reads = world.fs.reads() - before;
  REQUIRE(reads > 0);
  return reads;
}

}  // namespace

TEST_CASE("a page of list ends when it holds 16 MiB, and no row is lost") {
  World world;
  put_large_rows(world, 40);
  std::vector<std::string> ids;
  std::vector<size_t> sizes;
  json after = "";
  while (!after.is_null()) {
    const json page = world.ask("rows/list", {{"collection", "docs"}, {"limit", 1000}, {"after", after}, {"include", {"text"}}});
    CHECK(page.at("total") == 40);
    sizes.push_back(page.at("rows").size());
    for (const json& row : page.at("rows")) ids.push_back(row.at("id"));
    after = page.at("next");
    REQUIRE(sizes.size() < 50);
  }
  CHECK(sizes == std::vector<size_t>{16, 16, 8});
  REQUIRE(ids.size() == 40);
  for (int i = 0; i < 40; ++i) CHECK(ids[static_cast<size_t>(i)] == number_id(i));
  // The size counts what is in the answer, and not what is in the row.
  CHECK(world.ask("rows/list", {{"collection", "docs"}, {"limit", 1000}}).at("rows").size() == 40);
}

TEST_CASE("a page has at least one row, also if this row alone passes the limit") {
  World world;
  world.create_docs();
  // Each of these characters needs six in JSON, so 3 MiB of text become 18 MiB.
  const std::string text(3 * kMiB, '\x01');
  for (const char* id : {"a", "b"}) world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", id}, {"text", text}}}}});
  const json page = world.ask_text("rows/list", R"({"collection": "docs", "include": ["text"]})");
  CHECK(page.at("rows").size() == 1);
  CHECK(page.at("next") == "a");
  CHECK(page.at("rows")[0].at("text").at("body") == text);
}

TEST_CASE("get and search stop at 64 MiB and say what helps") {
  World world;
  put_large_rows(world, 70);
  std::vector<std::string> ids;
  for (int i = 0; i < 70; ++i) ids.push_back(number_id(i));
  const uint64_t one = reads_of_one(world);
  const auto check_refused = [&](const char* call, json body, const char* help) {
    const uint64_t before = world.fs.reads();
    const json error = world.error(call, body);
    CHECK(error.at("code") == "too_large");
    CHECK(error.at("message").get<std::string>().find(help) != std::string::npos);
    CHECK(error.at("message").get<std::string>().find("'include'") != std::string::npos);
    CHECK(world.fs.reads() - before <= 65 * one);  // the engine reads no row after the limit
    body["include"] = json::array();
    world.ask(call, body);
  };
  check_refused("rows/get", {{"collection", "docs"}, {"ids", ids}}, "fewer ids");
  check_refused("search", {{"collection", "docs"}, {"text", "word"}, {"k", 70}, {"include", {"text"}}}, "smaller 'k'");
  ids.resize(60);
  CHECK(world.ask("rows/get", {{"collection", "docs"}, {"ids", ids}}).at("rows").size() == 60);
}

TEST_CASE("ten thousand times the same large row") {
  World world;
  put_large_rows(world, 1);
  const uint64_t one = reads_of_one(world);
  const uint64_t before = world.fs.reads();
  CHECK(world.code("rows/get", {{"collection", "docs"}, {"ids", std::vector<std::string>(10'000, "r00")}}) == "too_large");
  CHECK(world.fs.reads() - before <= 65 * one);
}

TEST_CASE("the schema line of an export creates the same collection, also with another name") {
  World world;
  world.create_docs();
  world.ask_text("collections/fields", R"({"collection": "docs", "add_text": "title"})");
  const std::string line = must(world.service->schema_line("docs"));
  CHECK(line.ends_with("}\n"));
  json shown = world.ask("collections/show", {{"collection", "docs"}});
  CHECK(json::parse(line) == json{{"collection", "docs"}, {"schema", shown}});
  CHECK(must(world.service->use_schema_line("copy", line)));
  shown["name"] = "copy";
  CHECK(world.ask("collections/show", {{"collection", "copy"}}) == shown);
  CHECK(world.service->schema_line("nope").status().code() == Code::kNotFound);
}

TEST_CASE("a schema line fits only to a collection with the same schema") {
  World world;
  world.create_docs();
  world.ask_text("collections/fields", R"({"collection": "docs", "add_text": "title"})");
  const uint64_t seq = world.ask("stats").at("seq");
  json line = json::parse(must(world.service->schema_line("docs")));
  const auto use = [&](const json& schema) {
    line["schema"] = schema;
    return world.service->use_schema_line("docs", line.dump());
  };
  const json same = line.at("schema");
  CHECK(must(use(same)));
  json changed = same;
  changed["text"] = {"title", "body"};  // the order says only what was added first
  CHECK(must(use(changed)));
  const auto refused = [&](const char* path, const json& value) {
    json other = same;
    other[json::json_pointer(path)] = value;
    CAPTURE(path);
    CHECK_CODE(use(other).status(), Code::kAlreadyExists);
  };
  refused("/text", {"body"});
  refused("/fields/year", "float");
  refused("/fields/more", "int");
  refused("/vectors/v1/dim", 3);
  refused("/vectors/v1/metric", "l2");
  refused("/vectors/v1/model", "my-model-2");  // its vectors have no common meaning with ours
  refused("/vectors/v2", {{"dim", 1}, {"metric", "dot"}});
  CHECK(world.ask("stats").at("seq") == seq);
}

TEST_CASE("a line without a schema is a row, and a broken schema line is an error") {
  World world;
  world.create_docs();
  CHECK_FALSE(must(world.service->use_schema_line("docs", R"({"id": "a"})")));
  for (const char* line : {"", "[]", R"({"schema": {"name": "x"}})", R"({"collection": "x", "schema": {}})", R"({"collection": "x", "schema": 1})",
                           R"({"collection": "x", "schema": {"name": "x"}, "id": "a"})", R"({"collection": "x", "schema": {"name": "x", "y": 1}})"}) {
    CAPTURE(line);
    CHECK_CODE(world.service->use_schema_line("new", line).status(), Code::kInvalidArgument);
  }
  CHECK(world.ask("stats").at("seq") == 1);
}
