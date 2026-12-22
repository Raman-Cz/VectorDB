// Helpers for the tests of the simulated disk.
#pragma once

#include <functional>
#include <map>
#include <random>
#include <set>

#include "fs/sim_fs.h"
#include "test_util.h"

namespace vw::test {

inline Bytes block(uint8_t value, size_t size = kBlockSize) { return Bytes(size, value); }

// A new file with this content, written in one piece and not synced.
inline std::unique_ptr<File> new_file(Fs& fs, const std::string& path, const Bytes& content = {}) {
  auto file = must(fs.create(path));
  if (!content.empty()) REQUIRE_OK(file->write_at(0, content));
  return file;
}

// Runs `body` for many seeds on a fresh disk with the safe folder "db". `body` returns the name of
// what happened, or "" for nothing special. The result says how often each name came up. A test
// checks these numbers: a case that never occurs is a disk that has become kinder.
template <class Body>
std::map<std::string, int> outcomes(uint64_t seeds, Body body) {
  std::map<std::string, int> seen;
  for (uint64_t seed = 1; seed <= seeds; ++seed) {
    CAPTURE(seed);
    SimFs fs(seed);
    REQUIRE_OK(fs.create_folder("db"));
    REQUIRE_OK(fs.sync_folder("."));
    ++seen[body(fs)];
  }
  return seen;
}

inline std::string text(const std::map<std::string, int>& seen) {
  std::string out;
  for (const auto& [name, count] : seen) out += (name.empty() ? "nothing" : name) + ": " + std::to_string(count) + "  ";
  return out;
}

// Each of `names` came up at least `least` times, and nothing else came up.
#define CHECK_SEEN(seen, least, ...)                                            \
  do {                                                                          \
    const std::set<std::string> vw_names{__VA_ARGS__};                          \
    INFO(::vw::test::text(seen));                                               \
    for (const auto& vw_name : vw_names) {                                      \
      CAPTURE(vw_name);                                                         \
      CHECK((seen.contains(vw_name) ? seen.at(vw_name) : 0) >= (least));        \
    }                                                                           \
    for (const auto& [vw_name, vw_count] : seen) CHECK_MESSAGE(vw_names.contains(vw_name), vw_name); \
  } while (false)

}  // namespace vw::test
