// Random rows come back as they went in, for every kind of value.
#include <clocale>
#include <cmath>
#include <cstring>
#include <random>

#include "unit/service_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

class RandomRows {
 public:
  explicit RandomRows(uint32_t seed) : random_(seed) {}

  json row(int number) {
    json row = {{"id", "row " + std::to_string(number)}};
    // The metric is dot, so the stored numbers are the given ones.
    if (pick(4) > 0) row["vectors"] = {{"v", {number_near_float(), number_near_float(), 1.0}}};
    if (pick(4) > 0) row["text"] = {{"body", text()}};
    if (pick(4) > 0) {
      json metadata = json::object();
      for (int i = pick(5); i > 0; --i) metadata[text() + std::to_string(i)] = value(0);
      row["metadata"] = metadata;
    }
    return row;
  }

 private:
  int pick(int bound) { return static_cast<int>(random_() % static_cast<uint32_t>(bound)); }

  // Any float up to the longest vector that the engine takes (1e18), as the double with the same value.
  double number_near_float() {
    while (true) {
      const uint32_t bits = random_();
      float number;
      std::memcpy(&number, &bits, sizeof number);
      if (std::abs(number) < 1e17F) return number;
    }
  }
  int64_t integer() {
    switch (pick(4)) {
      case 0: return INT64_MIN;
      case 1: return INT64_MAX;
      case 2: return pick(100) - 50;
      default: return static_cast<int64_t>((uint64_t{random_()} << 32) | random_());
    }
  }
  double floating() {
    while (true) {
      const uint64_t bits = (uint64_t{random_()} << 32) | random_();
      double number;
      std::memcpy(&number, &bits, sizeof number);
      if (std::isfinite(number)) return number;
    }
  }
  std::string text() {
    static const std::vector<std::string> kParts = {"a", " ", "\"", "\\", "\n", "\t", std::string(1, '\0'), "\x01", "\x7f",
                                                    "é", "日本", "😀", "/", "</script>", "\u2028", "Ω", "{", "]"};
    std::string out;
    for (int i = pick(12); i > 0; --i) out += kParts[static_cast<size_t>(pick(static_cast<int>(kParts.size())))];
    return out;
  }
  json value(int depth) {
    switch (pick(depth < 4 ? 8 : 6)) {
      case 0: return nullptr;
      case 1: return pick(2) == 0;
      case 2: return integer();
      case 3: return floating();
      case 4: return static_cast<double>(pick(100));  // 5.0 stays a float
      case 5: return text();
      case 6: {
        json list = json::array();
        for (int i = pick(4); i > 0; --i) list.push_back(value(depth + 1));
        return list;
      }
      default: {
        json object = json::object();
        for (int i = pick(4); i > 0; --i) object[text()] = value(depth + 1);
        return object;
      }
    }
  }

  std::mt19937 random_;
};

// The library compares 5 and 5.0 as equal. Their types must be equal too.
void check_same(const json& got, const json& wanted) {
  REQUIRE_MESSAGE(got == wanted, "got ", got.dump(), " and not ", wanted.dump());
  CHECK(got.type() == wanted.type());
  if (!wanted.is_structured()) return;
  for (auto a = got.begin(), b = wanted.begin(); b != wanted.end(); ++a, ++b) {
    // The library reads a positive integer as unsigned.
    if (b->is_number_integer() && a->is_number_integer()) continue;
    check_same(*a, *b);
  }
}

// The answer has the shortest text for a float, so it differs from the double that went in.
void check_same_floats(const json& got, const json& wanted) {
  REQUIRE(got.size() == wanted.size());
  for (const auto& [name, vector] : wanted.items()) CHECK(got.at(name).get<std::vector<float>>() == vector.get<std::vector<float>>());
}

}  // namespace

TEST_CASE("random rows survive put, a flush, a restart, get and list") {
  World world;
  world.ask_text("collections/create", R"({"name": "c", "vectors": {"v": {"dim": 3, "metric": "dot"}}, "text": ["body"]})");
  const uint64_t seed = seed_or(20261222);
  CAPTURE(seed);
  RandomRows random(static_cast<uint32_t>(seed));
  json rows = json::array();
  for (int i = 0; i < 300; ++i) rows.push_back(random.row(i));
  for (size_t start = 0; start < rows.size(); start += 50) {
    const auto at = rows.begin() + static_cast<std::ptrdiff_t>(start);
    world.ask("rows/put", {{"collection", "c"}, {"rows", json(std::vector<json>(at, at + 50))}});
    if (start == 100) world.ask("admin/flush");
  }
  const auto check_all = [&] {
    for (const json& wanted : rows) {
      const json got = world.ask("rows/get", {{"collection", "c"}, {"ids", {wanted.at("id")}}}).at("rows").at(0);
      check_same_floats(got.at("vectors"), wanted.value("vectors", json::object()));
      for (const char* part : {"text", "metadata"}) check_same(got.at(part), wanted.value(part, json::object()));
    }
    const json listed = world.ask("rows/list", {{"collection", "c"}, {"limit", 1000}, {"include", {"vectors", "text", "metadata"}}});
    CHECK(listed.at("rows").size() == rows.size());
  };
  check_all();
  world.kill_and_open();
  check_all();
}

TEST_CASE("numbers do not follow the language of the program") {
  const char* german = std::setlocale(LC_ALL, "de_DE.UTF-8");  // the decimal point is a comma there
  if (german == nullptr) return;
  World world;
  world.create_docs();
  const std::string row = R"({"id":"a","vectors":{"v1":[0.6,0.8]},"text":{},"metadata":{"f":-1.25e-07}})";
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [)" + row + "]}");
  const service::Answer answer = world.service->call("rows/get", R"({"collection": "docs", "ids": ["a"]})");
  std::setlocale(LC_ALL, "C");
  CHECK_MESSAGE(answer.json.find(row) != std::string::npos, answer.json);
}

TEST_CASE("a row that a call returned can be put back") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "vector": [1, 0], "text": "x", "metadata": {"n": [1, {"b": null}]}}, {"id": "b"}]})");
  const json before = world.ask("rows/get", {{"collection", "docs"}, {"ids", {"a", "b"}}}).at("rows");
  world.ask("rows/put", {{"collection", "docs"}, {"rows", before}});
  CHECK(world.ask("rows/get", {{"collection", "docs"}, {"ids", {"a", "b"}}}).at("rows") == before);
}

TEST_CASE("integers stay exact and floats keep their type") {
  World world;
  world.create_docs();
  const std::string metadata = R"({"a":9007199254740993,"b":-9223372036854775808,"c":1.0,"d":0.1,"e":1e+300,"f":9223372036854775807})";
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "metadata": )" + metadata + "}]}");
  const service::Answer answer = world.service->call("rows/get", R"({"collection": "docs", "ids": ["a"], "include": ["metadata"]})");
  CHECK_MESSAGE(answer.json.find(R"("metadata":)" + metadata) != std::string::npos, answer.json);
}

TEST_CASE("the lines of an export are rows, and an import reads them") {
  World world;
  world.create_docs();
  world.ask_text("rows/put", R"({"collection": "docs", "rows": [{"id": "a", "vector": [1, 0], "text": "one\ntwo"}, {"id": "b"}, {"id": "c"}]})");
  const service::Service::Page first = must(world.service->list_lines("docs", "", 2));
  CHECK(first.rows == 2);
  CHECK(first.next == "b");
  CHECK(std::ranges::count(first.lines, '\n') == 2);
  const service::Service::Page second = must(world.service->list_lines("docs", *first.next, 2));
  CHECK(second.lines == "{\"id\":\"c\",\"vectors\":{},\"text\":{},\"metadata\":{}}\n");
  CHECK_FALSE(second.next.has_value());

  const std::string line = first.lines.substr(0, first.lines.find('\n'));
  std::optional<uint64_t> wrong_line;
  REQUIRE_OK(world.service->put_lines("docs", {line}, wrong_line));
  CHECK_FALSE(wrong_line.has_value());
  CHECK_CODE(world.service->put_lines("docs", {line, "{\"id\": 5}"}, wrong_line), Code::kInvalidArgument);
  CHECK(wrong_line == 1);
  CHECK_CODE(world.service->put_lines("docs", {line, line, "{"}, wrong_line), Code::kInvalidArgument);
  CHECK(wrong_line == 2);
  CHECK_CODE(world.service->put_lines("docs", {R"([{"id": "x"}])"}, wrong_line), Code::kInvalidArgument);
  CHECK_CODE(world.service->put_lines("docs", {R"({"id": "x", "vector": [1]})"}, wrong_line), Code::kInvalidArgument);
  CHECK(wrong_line == 0);
  CHECK(world.ask("stats").at("seq") == 3);
}

TEST_CASE("raw vectors of a C program") {
  World world;
  world.create_docs();
  const std::vector<float> numbers = {1, 0, 0, 1};
  const auto put = [&](const char* rows, const service::RawVectors& vectors) {
    return world.service->call("rows/put", std::string(R"({"collection": "docs", "rows": )") + rows + "}", {}, vectors);
  };
  CHECK(put(R"([{"id": "a"}, {"id": "b", "text": "x"}])", {"", numbers, 2}).ok());
  CHECK(put(R"([{"id": "c"}, {"id": "d"}])", {"v1", numbers, 2}).ok());
  CHECK(world.ask("rows/get", {{"collection", "docs"}, {"ids", {"b", "d"}}}).at("rows")[1].at("vectors") == json{{"v1", {0.0, 1.0}}});
  // Wrong counts, twice the same vector, and calls that take no vectors.
  CHECK(put(R"([{"id": "a"}])", {"", numbers, 2}).http_status == 400);
  CHECK(put(R"([{"id": "a"}, {"id": "b"}, {"id": "c"}])", {"", numbers, 2}).http_status == 400);
  CHECK(put(R"([{"id": "a"}])", {"", numbers, 3}).http_status == 400);
  CHECK(put(R"([{"id": "a"}])", {"", {}, 0}).http_status == 400);
  CHECK(put(R"([{"id": "a", "vector": [1, 0]}, {"id": "b"}])", {"", numbers, 2}).http_status == 400);
  CHECK(world.service->call("stats", "", {}, service::RawVectors{"", numbers, 4}).http_status == 400);
  CHECK(world.service->call("search", R"({"collection": "docs"})", {}, service::RawVectors{"", numbers, 4}).http_status == 400);
}
