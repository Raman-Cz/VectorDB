// Each allocation of a call fails once, one after the other. The caller always gets an error, and the
// database goes on. Only the thread of the caller has no memory here. The threads of the engine have
// their own tests.
#include <cstring>
#include <string>

#include "json/json.hpp"
#include "test_util.h"
#include "unit/service_failing_new.h"
#include "vecwell.h"

using namespace vw;
using namespace vw::test;
using nlohmann::json;

namespace {

struct Tried {
  bool failed = false;  // an allocation failed during the call
  int result = VECWELL_OK;
  bool has_answer = false;
  std::string code;
};

// Runs the function, which takes `answer` and `answer_length`, while allocation `number` fails.
template <class Function>
Tried try_with(int number, const Function& function) {
  char* answer = nullptr;
  size_t length = 77;
  Tried tried;
  {
    const FailingNew armed(number, FailIn::kThisThread);
    tried.result = function(&answer, &length);
    tried.failed = FailingNew::has_failed();
  }
  tried.has_answer = answer != nullptr;
  CHECK(length == (answer == nullptr ? 0 : std::strlen(answer)));
  if (answer != nullptr) {
    const json parsed = json::parse(answer);
    CHECK(parsed.contains("error") == (tried.result == VECWELL_ERROR));
    if (parsed.contains("error")) tried.code = parsed["error"].at("code");
  }
  vecwell_free(answer);
  return tried;
}

int call(vecwell_db db, const std::string& name, const std::string& body, char** answer, size_t* length) {
  return vecwell_call(db, name.c_str(), body.data(), body.size(), answer, length);
}
json ask(vecwell_db db, const std::string& name, const std::string& body) {
  char* answer = nullptr;
  size_t length = 0;
  const int result = call(db, name, body, &answer, &length);
  REQUIRE(answer != nullptr);
  const json parsed = json::parse(answer);
  vecwell_free(answer);
  REQUIRE_MESSAGE(result == VECWELL_OK, name, " ", parsed.dump());
  return parsed;
}

// Repeats a call until it needs no more memory. Returns the number of errors.
template <class Function>
int fail_each_allocation(const Function& function) {
  int errors = 0;
  for (int number = 1;; ++number) {
    CAPTURE(number);
    const Tried tried = try_with(number, function);
    if (!tried.failed) {
      // After an error, a write may have happened. Then a new field exists already.
      CHECK_MESSAGE((tried.result == VECWELL_OK || tried.code == "already_exists"), tried.code);
      return errors;
    }
    // A part of the code can do without the memory, and then the call is a success.
    if (tried.result == VECWELL_ERROR) ++errors;
    if (tried.result == VECWELL_ERROR && tried.has_answer) CHECK((tried.code == "internal" || tried.code == "resource_exhausted"));
  }
}

}  // namespace

TEST_CASE("without memory for the text of an answer, the answer is NULL and its length is 0") {
  int lost_answers = 0;
  for (int number = 1;; ++number) {
    CAPTURE(number);
    // This call never reaches a database, so each round needs the same memory. try_with() checks the length.
    const Tried tried = try_with(number, [](char** answer, size_t* length) { return vecwell_call(0, "health", "{}", 2, answer, length); });
    CHECK(tried.result == VECWELL_ERROR);
    if (!tried.failed) break;
    if (!tried.has_answer) ++lost_answers;
  }
  CHECK(lost_answers == 1);
}

TEST_CASE("without memory, every call is an error, and the database goes on") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  const std::string options = json{{"backup_dir", temp.path()}}.dump();
  vecwell_db db = 0;
  REQUIRE(vecwell_open(folder.c_str(), options.data(), options.size(), &db, nullptr, nullptr) == VECWELL_OK);
  ask(db, "collections/create", R"({"name": "docs", "vectors": {"v": {"dim": 2, "metric": "dot"}}, "text": ["body"], "fields": {"year": "int"}})");
  struct Example {
    std::string name;
    std::string body;
  };
  const Example examples[] = {
      {"rows/put", R"({"collection": "docs", "rows": [{"id": "a", "vector": [1, 2], "text": "hello", "metadata": {"year": 1}}, {"id": "b"}]})"},
      {"rows/set", R"({"collection": "docs", "rows": [{"id": "a", "metadata": {"year": 2}}]})"},
      {"rows/get", R"({"collection": "docs", "ids": ["a"]})"},
      {"rows/list", R"({"collection": "docs"})"},
      {"search", R"({"collection": "docs", "vector": [1, 2], "text": "hello", "filter": {"gte": ["year", 1]}, "include": ["text", "vectors"]})"},
      {"quality", R"({"collection": "docs", "samples": 2})"},
      {"rows/delete", R"({"collection": "docs", "ids": ["b"]})"},
      {"collections/list", "{}"},
      {"collections/show", R"({"collection": "docs"})"},
      {"collections/fields", R"({"collection": "docs", "add_text": "title"})"},
      {"stats", "{}"},
      {"health", "{}"},
      {"admin/flush", "{}"},
      {"admin/merge", "{}"},
      {"admin/purge", "{}"},
      {"admin/check", "{}"},
  };
  for (const Example& example : examples) {
    CAPTURE(example.name);
    CHECK(fail_each_allocation([&](char** answer, size_t* length) { return call(db, example.name, example.body, answer, length); }) > 0);
    CHECK(ask(db, "health", "{}").at("state") == "ready");
  }
  const float numbers[] = {3, 4};
  const std::string row = R"({"collection": "docs", "rows": [{"id": "c"}]})";
  CHECK(fail_each_allocation([&](char** answer, size_t* length) {
          return vecwell_put_vectors(db, row.data(), row.size(), nullptr, numbers, 1, 2, answer, length);
        }) > 0);
  CHECK(fail_each_allocation([&](char** answer, size_t* length) {
          return vecwell_set_vectors(db, row.data(), row.size(), nullptr, numbers, 1, 2, answer, length);
        }) > 0);
  const json found = ask(db, "rows/get", R"({"collection": "docs", "ids": ["a", "c"]})");
  CHECK_MESSAGE(found.at("missing").empty(), found.dump());
  CHECK(vecwell_close(db, nullptr, nullptr) == VECWELL_OK);
}

TEST_CASE("an open without memory is an error, and the next open works") {
  const TempFolder temp;
  int errors = 0;
  for (int number = 1;; ++number) {
    CAPTURE(number);
    const std::string folder = temp.path() + "/" + std::to_string(number);
    vecwell_db db = 0;
    const Tried tried = try_with(number, [&](char** answer, size_t* length) { return vecwell_open(folder.c_str(), nullptr, 0, &db, answer, length); });
    CHECK((db != 0) == (tried.result == VECWELL_OK));
    if (tried.result == VECWELL_ERROR) {
      ++errors;
      char* answer = nullptr;
      const int result = vecwell_open(folder.c_str(), nullptr, 0, &db, &answer, nullptr);
      const std::string text = answer;
      vecwell_free(answer);
      CHECK_MESSAGE(result == VECWELL_OK, text);
    }
    if (db != 0) CHECK(vecwell_close(db, nullptr, nullptr) == VECWELL_OK);
    if (!tried.failed) break;
  }
  CHECK(errors > 50);
}

TEST_CASE("a check without memory is an error, and no fault of the database") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  vecwell_db db = 0;
  REQUIRE(vecwell_open(folder.c_str(), nullptr, 0, &db, nullptr, nullptr) == VECWELL_OK);
  REQUIRE(vecwell_close(db, nullptr, nullptr) == VECWELL_OK);
  int wrong_faults = 0;
  CHECK(fail_each_allocation([&](char** answer, size_t* length) {
          const int result = vecwell_check_folder(folder.c_str(), answer, length);
          if (result == VECWELL_OK && *answer != nullptr && std::strstr(*answer, "\"ok\":true") == nullptr) ++wrong_faults;
          return result;
        }) > 0);
  CHECK(wrong_faults == 0);
}

TEST_CASE("without memory during a close, the folder is free afterwards") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  int failures = 0;
  for (int number = 1;; ++number) {
    CAPTURE(number);
    vecwell_db db = 0;
    REQUIRE(vecwell_open(folder.c_str(), nullptr, 0, &db, nullptr, nullptr) == VECWELL_OK);
    const Tried tried = try_with(number, [&](char** answer, size_t* length) { return vecwell_close(db, answer, length); });
    if (!tried.failed) break;
    ++failures;
    vecwell_close(db, nullptr, nullptr);
  }
  CHECK(failures > 0);
}
