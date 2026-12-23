// A row whose parts are easy to find in a file, for the tests of the purge.
#pragma once

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "engine_test_machine.h"

namespace vw::test {

inline Bytes bytes_of(const std::string& text) { return {text.begin(), text.end()}; }
inline Bytes bytes_of(const std::vector<float>& numbers) {
  ByteWriter out;
  for (const float number : numbers) out.put(number);
  return out.take();
}

inline std::vector<std::string> files_with(SimFs& fs, const Bytes& needle) {
  std::vector<std::string> out;
  for (const std::string& name : must(fs.list("db"))) {
    const std::optional<Bytes> content = fs.content("db/" + name);  // empty: a thread has just removed the file
    if (content && !std::ranges::search(*content, needle).empty()) out.push_back(name);
  }
  return out;
}

inline const std::vector<float> kSecretVector = {0.123456F, 0.654321F};
inline Row secret_row(const std::string& id = "secretid") {
  return {id, {{"v", kSecretVector}}, {{"body", "secretword and more"}}, {{"n", value(1)}, {"free", value("secretvalue")}}};
}
// What a purged row must not leave behind.
inline std::map<std::string, Bytes> secrets() {
  return {{"id", bytes_of(std::string("secretid"))}, {"vector", bytes_of(kSecretVector)}, {"text", bytes_of(std::string("secretword and more"))},
          {"word", bytes_of(std::string("secretword"))}, {"metadata", bytes_of(std::string("secretvalue"))}};
}
inline void check_gone(SimFs& fs) {
  for (const auto& [what, needle] : secrets()) {
    CAPTURE(what);
    CHECK(files_with(fs, needle).empty());
  }
}

inline bool possible(const Database& db, Step step) {
  const std::vector<Step> steps = db.possible_steps();
  return std::ranges::find(steps, step) != steps.end();
}

// Runs one step of the background work of a purge. A publish goes before a build.
inline Status run_any_step(Machine& m) {
  for (const Step step : {Step::kMergePublish, Step::kFlushPublish, Step::kMergeBuild, Step::kFlushBuild}) {
    if (possible(*m.db, step)) return m.db->run_step(step);
  }
  return invalid("no step is possible");
}

// Runs every step that is possible, and `between` before each, until the purge has reached its target.
inline void run_purge(Machine& m, uint64_t target, const std::function<void()>& between = [] {}) {
  for (int i = 0; m.db->stats().purged_seq < target; ++i) {
    REQUIRE(i < 100);
    between();
    REQUIRE_OK(run_any_step(m));
  }
}

}  // namespace vw::test
