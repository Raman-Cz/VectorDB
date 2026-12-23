// The C interface, called through the shared library.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <set>
#include <thread>

#include "unit/capi_test_handle.h"

using namespace vw;
using namespace vw::test;

extern "C" int run_c_example(const char* folder, char* found, size_t found_size);

namespace {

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
  CHECK(names == std::set<std::string>{"vecwell_call", "vecwell_check_folder", "vecwell_close", "vecwell_free", "vecwell_open",
                                       "vecwell_put_vectors", "vecwell_set_vectors", "vecwell_version"});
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
  CHECK(db.put_vectors({{"collection", "docs"}, {"rows", json::array()}}, nullptr, nullptr, 0, 2).answer.at("inserted") == 0);
  CHECK(db.put_vectors(one, nullptr, numbers.data(), 2, 2).code() == "invalid_argument");
  CHECK(db.put_vectors(one, nullptr, numbers.data(), 1, 3).code() == "invalid_argument");
  CHECK(db.put_vectors(one, "nope", numbers.data(), 1, 2).result == VECWELL_ERROR);
  // rows * dim is 4 after a wrap-around of 64 bits.
  CHECK(db.put_vectors(one, nullptr, numbers.data(), (size_t{1} << 62) + 1, 4).code() == "too_large");
}

TEST_CASE("raw vectors change only this vector of a row") {
  const TempFolder temp;
  const Handle db(temp.path() + "/db");
  REQUIRE(db.call("collections/create", kDocs).result == VECWELL_OK);
  REQUIRE(db.call("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"vector", {1, 2}}, {"text", "keep me"}}}}}).result == VECWELL_OK);
  const std::vector<float> numbers = {3, 4, 5, 6};
  const Outcome changed = db.set_vectors({{"collection", "docs"}, {"rows", {{{"id", "a"}}, {{"id", "zz"}}}}}, nullptr, numbers.data(), 2, 2);
  CHECK(changed.answer.at("changed") == 1);
  CHECK(changed.answer.at("missing") == json{"zz"});
  const json row = db.call("rows/get", {{"collection", "docs"}, {"ids", {"a"}}}).answer.at("rows")[0];
  CHECK(row.at("vectors") == json{{"v1", {3, 4}}});
  CHECK(row.at("text") == json{{"body", "keep me"}});

  const json one = {{"collection", "docs"}, {"rows", {{{"id", "a"}}}}};
  CHECK(db.set_vectors(one, "nope", numbers.data(), 1, 2).result == VECWELL_ERROR);
  CHECK(db.set_vectors(one, nullptr, numbers.data(), 2, 2).code() == "invalid_argument");
  CHECK(db.set_vectors({{"collection", "docs"}, {"rows", {{{"id", "a"}, {"vector", {1, 2}}}}}}, nullptr, numbers.data(), 1, 2).code() == "invalid_argument");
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
             vecwell_call(db.db, "search", query.data(), query.size(), nullptr, nullptr) == VECWELL_OK &&
             vecwell_call(db.db, "stats", "{}", 2, nullptr, nullptr) == VECWELL_OK) {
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

TEST_CASE("close ends a purge that waits for a damaged file") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  const Handle db(folder);
  REQUIRE(db.call("collections/create", kDocs).result == VECWELL_OK);
  REQUIRE(db.call("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"text", "needle"}}, {{"id", "b"}, {"text", "hay"}}}}}).result == VECWELL_OK);
  REQUIRE(db.call("admin/flush", json::object()).result == VECWELL_OK);
  bool changed = false;
  for (const auto& entry : std::filesystem::directory_iterator(folder)) {
    if (entry.path().extension() != ".seg") continue;
    std::fstream file(entry.path(), std::ios::in | std::ios::out | std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const size_t at = bytes.find("hay");
    if (at == std::string::npos) continue;
    file.seekp(static_cast<std::streamoff>(at));
    file.put('X');
    changed = true;
  }
  REQUIRE(changed);
  REQUIRE(db.call("rows/delete", {{"collection", "docs"}, {"ids", {"a"}}}).result == VECWELL_OK);
  std::future<Outcome> purge = std::async(std::launch::async, [&] { return db.call("admin/purge", {{"wait", true}}); });
  const auto held_up = [&] {
    const json state = db.call("stats", json::object()).answer.at("purge");
    return state != nullptr && state.at("error").is_string();
  };
  while (!held_up()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  db.close();
  CHECK(purge.get().code() == "outcome_unknown");
}
