#include "base/plant.h"

#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <string_view>

namespace vw::hooks {
namespace {

struct State {
  std::mutex mutex;  // protects every member below
  std::string active;
  std::map<std::string, uint64_t, std::less<>> probes;  // less<>: a look needs no copy of the name
  std::set<std::string, std::less<>> seen;
  uint64_t lost = 0;
  State() {
    // The planted bug can come from the environment, so a script can try each one.
    if (const char* name = std::getenv("VW_PLANT")) active = name;
  }
};

State& state() {
  static State instance;
  return instance;
}

}  // namespace

bool plant_is_on(const char* name) noexcept {
  State& s = state();
  std::lock_guard lock(s.mutex);
  try {
    if (!s.seen.contains(std::string_view(name))) s.seen.insert(name);
  } catch (const std::bad_alloc&) {
    ++s.lost;
  }
  return s.active == name;
}

void set_plant(const std::string& name) {
  State& s = state();
  std::lock_guard lock(s.mutex);
  s.active = name;
}

void hit_probe(const char* name) noexcept {
  State& s = state();
  std::lock_guard lock(s.mutex);
  try {
    const auto probe = s.probes.find(std::string_view(name));
    if (probe != s.probes.end()) {
      ++probe->second;
    } else {
      s.probes.emplace(name, 1);
    }
  } catch (const std::bad_alloc&) {
    ++s.lost;
  }
}

uint64_t probe_count(const std::string& name) {
  State& s = state();
  std::lock_guard lock(s.mutex);
  auto it = s.probes.find(name);
  return it == s.probes.end() ? 0 : it->second;
}

std::vector<std::string> seen_plants() {
  State& s = state();
  std::lock_guard lock(s.mutex);
  std::vector<std::string> names(s.seen.begin(), s.seen.end());
  if (s.lost > 0) names.push_back("(" + std::to_string(s.lost) + " times a name found no memory)");
  return names;
}

uint64_t lost_names() {
  State& s = state();
  std::lock_guard lock(s.mutex);
  return s.lost;
}

void reset_probes() {
  State& s = state();
  std::lock_guard lock(s.mutex);
  s.probes.clear();
}

}  // namespace vw::hooks
