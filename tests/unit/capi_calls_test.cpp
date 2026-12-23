// The C interface, called through the shared library.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <set>
#include <thread>

#include "json/json.hpp"
#include "test_util.h"
#include "vecwell.h"

using namespace vw;
using namespace vw::test;
using nlohmann::json;

extern "C" int run_c_example(const char* folder, char* found, size_t found_size);

namespace {

struct Outcome {
  int result;
  json answer;
  std::string code() const { return answer.contains("error") ? answer["error"].value("code", "") : ""; }
};

// Checks the promises about `answer` in passing.
Outcome take(int result, char* answer, size_t length) {
  REQUIRE(answer != nullptr);
  CHECK(std::strlen(answer) == length);
  const Outcome outcome{result, json::parse(answer)};
  CHECK(outcome.answer.contains("error") == (result == VECWELL_ERROR));
  vecwell_free(answer);
  return outcome;
}

class Handle {
 public:
  explicit Handle(const std::string& folder, const std::string& options = "") {
    char* answer = nullptr;
    size_t length = 0;
    const int result = vecwell_open(folder.c_str(), options.data(), options.size(), &db, &answer, &length);
    opened = take(result, answer, length);
  }
  ~Handle() { vecwell_close(db, nullptr, nullptr); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;

  Outcome call(const char* name, const json& body) const {
    const std::string text = body.dump();
    char* answer = nullptr;
    size_t length = 0;
    const int result = vecwell_call(db, name, text.data(), text.size(), &answer, &length);
    return take(result, answer, length);
  }
  Outcome put_vectors(const json& body, const char* field, const float* numbers, size_t rows, size_t dim) const {
    const std::string text = body.dump();
    char* answer = nullptr;
    size_t length = 0;
    const int result = vecwell_put_vectors(db, text.data(), text.size(), field, numbers, rows, dim, &answer, &length);
    return take(result, answer, length);
  }
  Outcome close() const {
    char* answer = nullptr;
    size_t length = 0;
    const int result = vecwell_close(db, &answer, &length);
    return take(result, answer, length);
  }

  vecwell_db db = 0;
  Outcome opened;
};

const json kDocs = {{"name", "docs"}, {"vectors", {{"v1", {{"dim", 2}, {"metric", "dot"}}}}}, {"text", {"body"}}};

}  // namespace

TEST_CASE("the example of the header works in a C program") {
  const TempFolder temp;
  char found[1000];
  CHECK(run_c_example((temp.path() + "/db").c_str(), found, sizeof found) == 0);
  CHECK(json::parse(found).at("results")[0].at("id") == "c");
  CHECK(std::string(vecwell_version()) == "0.1.0");
}

TEST_CASE("the library exports the functions of the header and nothing else") {
  std::FILE* list = ::popen("nm -g --defined-only '" VW_LIBRARY "' 2>/dev/null || nm -gU '" VW_LIBRARY "'", "r");
  REQUIRE(list != nullptr);
  std::set<std::string> names;
  char line[4096];
  while (std::fgets(line, sizeof line, list) != nullptr) {
    std::string name(line);
    name = name.substr(name.rfind(' ') + 1);
    names.insert(name.substr(name.starts_with("_") ? 1 : 0, name.find('\n') - (name.starts_with("_") ? 1 : 0)));
  }
  ::pclose(list);
  CHECK(names == std::set<std::string>{"vecwell_call", "vecwell_close", "vecwell_free", "vecwell_open", "vecwell_put_vectors", "vecwell_version"});
}

TEST_CASE("open says why it failed") {
  const TempFolder temp;
  CHECK(Handle("").opened.code() == "invalid_argument");
  CHECK(Handle(temp.path() + "/a/b/c").opened.result == VECWELL_ERROR);
  CHECK(Handle(temp.path() + "/db", R"({"backup": "x"})").opened.code() == "invalid_argument");
  CHECK(Handle(temp.path() + "/db", "[").opened.code() == "invalid_argument");
  char* answer = nullptr;
  CHECK(vecwell_open(nullptr, nullptr, 0, nullptr, &answer, nullptr) == VECWELL_ERROR);
  vecwell_free(answer);
  vecwell_db db = 7;
  CHECK(vecwell_open(nullptr, nullptr, 0, &db, nullptr, nullptr) == VECWELL_ERROR);
  CHECK(db == 0);

}

TEST_CASE("a link to the folder opens the same database") {
  const TempFolder temp;
  const Handle first(temp.path() + "/db");
  REQUIRE(first.db != 0);
  REQUIRE(::symlink((temp.path() + "/db").c_str(), (temp.path() + "/link").c_str()) == 0);
  const Handle second(temp.path() + "/link");
  REQUIRE(second.db != 0);
  REQUIRE(first.call("collections/create", kDocs).result == VECWELL_OK);
  CHECK(second.call("rows/list", {{"collection", "docs"}}).result == VECWELL_OK);
}

TEST_CASE("NULL pointers and a closed database are errors") {
  const TempFolder temp;
  const Handle db(temp.path() + "/db");
  char* answer = nullptr;
  size_t length = 0;
  CHECK(take(vecwell_call(db.db, nullptr, nullptr, 0, &answer, &length), answer, length).code() == "invalid_argument");
  CHECK(take(vecwell_call(db.db, "stats", nullptr, 5, &answer, &length), answer, length).code() == "invalid_argument");
  CHECK(take(vecwell_call(db.db, "stats", nullptr, 0, &answer, &length), answer, length).result == VECWELL_OK);
  CHECK(vecwell_call(db.db, "stats", nullptr, 0, nullptr, nullptr) == VECWELL_OK);
  CHECK(vecwell_call(db.db, "stats", nullptr, 0, nullptr, &length) == VECWELL_OK);
  CHECK(length > 0);
  vecwell_free(nullptr);
  CHECK(db.close().result == VECWELL_OK);
  CHECK(db.close().code() == "invalid_argument");
  CHECK(db.call("stats", json::object()).code() == "invalid_argument");
  CHECK(vecwell_call(0, "stats", nullptr, 0, nullptr, nullptr) == VECWELL_ERROR);
  CHECK(vecwell_call(UINT64_MAX, "stats", nullptr, 0, nullptr, nullptr) == VECWELL_ERROR);
}

TEST_CASE("a text needs no zero byte at its end") {
  const TempFolder temp;
  const Handle db(temp.path() + "/db");
  // The memory checker would see a read behind the end of this block.
  const std::string text = R"({"name": "docs"})";
  const std::vector<char> exact(text.begin(), text.end());
  CHECK(vecwell_call(db.db, "collections/create", exact.data(), exact.size(), nullptr, nullptr) == VECWELL_OK);
}

TEST_CASE("raw vectors give the same rows as JSON") {
  const TempFolder temp;
  const Handle db(temp.path() + "/db");
  REQUIRE(db.call("collections/create", kDocs).result == VECWELL_OK);
  const std::vector<float> numbers = {0.1F, 0.2F, 0.3F, 0.4F};
  CHECK(db.put_vectors({{"collection", "docs"}, {"rows", {{{"id", "a"}}, {{"id", "b"}, {"text", "x"}}}}}, nullptr, numbers.data(), 2, 2).result == VECWELL_OK);
  CHECK(db.call("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "c"}, {"vector", {0.3, 0.4}}}}}}).result == VECWELL_OK);
  const json rows = db.call("rows/get", {{"collection", "docs"}, {"ids", {"b", "c"}}}).answer.at("rows");
  CHECK(rows[0].at("vectors") == rows[1].at("vectors"));

  const json one = {{"collection", "docs"}, {"rows", {{{"id", "d"}}}}};
  CHECK(db.put_vectors(one, "v1", numbers.data(), 1, 2).result == VECWELL_OK);
  CHECK(db.put_vectors(one, nullptr, nullptr, 1, 2).code() == "invalid_argument");
  CHECK(db.put_vectors(one, nullptr, numbers.data(), 0, 2).code() == "invalid_argument");
  CHECK(db.put_vectors(one, nullptr, numbers.data(), 2, 2).code() == "invalid_argument");
  CHECK(db.put_vectors(one, nullptr, numbers.data(), 1, 3).code() == "invalid_argument");
  CHECK(db.put_vectors(one, "nope", numbers.data(), 1, 2).result == VECWELL_ERROR);
  // rows * dim is 4 after a wrap-around of 64 bits.
  CHECK(db.put_vectors(one, nullptr, numbers.data(), (size_t{1} << 62) + 1, 4).code() == "too_large");
}

TEST_CASE("two handles of one folder are one database, until both are closed") {
  const TempFolder temp;
  const Handle one(temp.path() + "/db");
  const Handle two(temp.path() + "/db");
  CHECK(one.db != two.db);
  REQUIRE(one.call("collections/create", kDocs).result == VECWELL_OK);
  CHECK(one.close().result == VECWELL_OK);
  const json stats = two.call("stats", json::object()).answer;
  CHECK(stats.at("collections").contains("docs"));
  CHECK(two.close().result == VECWELL_OK);
  const Handle again(temp.path() + "/db");
  CHECK(again.call("stats", json::object()).answer.at("epoch").get<uint64_t>() > stats.at("epoch").get<uint64_t>());
}

TEST_CASE("close while other threads call") {
  const TempFolder temp;
  const Handle db(temp.path() + "/db");
  REQUIRE(db.call("collections/create", kDocs).result == VECWELL_OK);
  std::atomic<int> good = 0;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      const std::string text = json{{"collection", "docs"}, {"durability", "os"}, {"rows", {{{"id", std::to_string(t)}, {"vector", {1, 2}}}}}}.dump();
      const std::string query = json{{"collection", "docs"}, {"vector", {1, 2}}}.dump();
      while (vecwell_call(db.db, "rows/put", text.data(), text.size(), nullptr, nullptr) == VECWELL_OK &&
             vecwell_call(db.db, "search", query.data(), query.size(), nullptr, nullptr) == VECWELL_OK) {
        ++good;
      }
    });
  }
  while (good < 100) std::this_thread::yield();
  CHECK(db.close().result == VECWELL_OK);
  for (std::thread& thread : threads) thread.join();
  CHECK(Handle(temp.path() + "/db").call("stats", json::object()).answer.at("collections").at("docs").at("rows") == 4);
}

TEST_CASE("open and close of one folder in many threads never show an empty database") {
  const TempFolder temp;
  REQUIRE(Handle(temp.path() + "/db").call("collections/create", kDocs).result == VECWELL_OK);
  std::atomic<int> wrong = 0;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 300; ++i) {
        const Handle db(temp.path() + "/db");
        const json answer = db.call("collections/list", json::object()).answer;
        if (!answer.contains("collections") || answer["collections"].size() != 1) ++wrong;
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  CHECK(wrong == 0);
}

TEST_CASE("a backup goes below the folder of the options") {
  const TempFolder temp;
  const Handle db(temp.path() + "/db", json{{"backup_dir", temp.path()}}.dump());
  const Outcome outcome = db.call("admin/backup", {{"name", "copy"}});
  CHECK(outcome.result == VECWELL_OK);
  CHECK(Handle(temp.path() + "/copy").opened.result == VECWELL_OK);
}
