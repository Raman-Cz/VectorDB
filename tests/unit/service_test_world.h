// A service on a simulated machine, and answers as JSON of the library. The library checks in
// passing that every answer is valid JSON.
#pragma once

#include <string>

#include "json/json.hpp"
#include "service/service.h"
#include "test_util.h"
#include "unit/engine_test_machine.h"

namespace vw::test {

using nlohmann::json;

struct World : Machine {
  explicit World(const Options& the_options = manual_options()) : Machine(1, the_options) {
    REQUIRE_OK(open());
    service.emplace(db);
  }
  ~World() { service.reset(); }

  // The answer must be a success.
  json ask(std::string_view name, const json& body = json::object()) { return ask_text(name, body.dump()); }
  json ask_text(std::string_view name, std::string_view body) {
    const service::Answer answer = service->call(name, body);
    REQUIRE_MESSAGE(answer.http_status == 200, std::string(name), " ", std::string(body).substr(0, 300), " -> ", answer.json);
    return json::parse(answer.json);
  }
  // The answer must be an error. Returns its inner object.
  json error(std::string_view name, const json& body) { return error_text(name, body.dump()); }
  json error_text(std::string_view name, std::string_view body) {
    const service::Answer answer = service->call(name, body);
    REQUIRE_MESSAGE(answer.http_status != 200, std::string(name), " ", std::string(body).substr(0, 300), " -> ", answer.json);
    const json parsed = json::parse(answer.json);
    CHECK(parsed.size() == 1);
    CHECK(parsed.at("error").at("message").get<std::string>() != "");
    return parsed.at("error");
  }
  std::string code(std::string_view name, const json& body) { return error(name, body).at("code"); }
  std::string code_text(std::string_view name, std::string_view body) { return error_text(name, body).at("code"); }

  // It rises at each open, by a step that nobody can guess.
  uint64_t epoch() { return ask("stats").at("epoch").get<uint64_t>(); }

  // The process dies and starts again.
  void kill_and_open() {
    service.reset();  // it also owns the database
    process_kill();
    REQUIRE_OK(open());
    service.emplace(db);
  }

  // The collection of the examples in docs/API.md, with 2 numbers in a vector.
  void create_docs() {
    ask("collections/create", {{"name", "docs"},
                               {"vectors", {{"v1", {{"dim", 2}, {"metric", "cosine"}, {"model", "my-model-1"}}}}},
                               {"default_vector", "v1"},
                               {"text", {"body"}},
                               {"fields", {{"tenant", "string"}, {"year", "int"}}}});
  }

  // merge, purge, check, backup and salvage are built by other authors. A test that needs one of
  // them asks here. It starts to work by itself on the day when the engine has the call.
  bool waits_for_engine(std::string_view name, const json& body = json::object()) {
    const service::Answer answer = service->call(name, body.dump());
    if (answer.json.find("is not in this version yet") == std::string::npos) return false;
    MESSAGE("WAITS FOR THE ENGINE: ", std::string(name));
    return true;
  }

  std::optional<service::Service> service;
};

}  // namespace vw::test
