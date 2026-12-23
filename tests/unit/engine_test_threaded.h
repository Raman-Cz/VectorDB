// A database in normal mode: it has its threads, the disk is simulated, and the clock is the real one.
#pragma once

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "build_kind.h"
#include "engine_test_machine.h"

namespace vw::test {

inline Options threaded(uint64_t flush_bytes) {
  Options options = manual_options();
  options.manual = false;
  options.flush_bytes = flush_bytes;
  return options;
}

struct Threaded {
  explicit Threaded(const Options& the_options, uint64_t seed = 1) : fs(seed), random(seed), options(the_options) { open(); }
  ~Threaded() { db.reset(); }
  Threaded(const Threaded&) = delete;
  Threaded& operator=(const Threaded&) = delete;
  void open() {
    db.reset();
    db = must(Database::open(env, "db", options));
    if (db->stats().collections.empty()) must(db->create_collection(docs_spec()));
  }
  // The machine stops, the old program is gone, and the machine starts again.
  void power_cut() {
    fs.stop();
    db.reset();
    fs.power_cut();
  }
  int64_t segments_made() const {
    const std::vector<std::string> trace = fs.trace();
    return std::ranges::count_if(trace, [](const std::string& line) {
      return line.find("create ") != std::string::npos && line.find(".seg") != std::string::npos;
    });
  }
  SimFs fs;
  SimRandom random;
  Env env{fs, real_env().clock, random};
  Options options;
  std::shared_ptr<Database> db;
};

// The limit only ends a test that hangs. It says nothing about speed.
template <typename Question>
bool becomes_true(Question question) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(kFastBuild ? 60 : 600);
  while (std::chrono::steady_clock::now() < end) {
    if (question()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

}  // namespace vw::test
