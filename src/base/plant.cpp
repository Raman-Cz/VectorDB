#include "base/plant.h"

#include <cstdlib>
#include <map>
#include <mutex>
#include <set>

namespace vw::hooks {
namespace {

struct State {
  std::mutex mutex;  // protects every member below
  std::string active;
  std::map<std::string, uint64_t> probes;
  std::set<std::string> seen;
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

bool plant_is_on(const char* name) {
  State& s = state();
  std::lock_guard lock(s.mutex);
  s.seen.insert(name);
  return s.active == name;
}

void set_plant(const std::string& name) {
  State& s = state();
  std::lock_guard lock(s.mutex);
  s.active = name;
}

void hit_probe(const char* name) {
  State& s = state();
  std::lock_guard lock(s.mutex);
  ++s.probes[name];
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
  return {s.seen.begin(), s.seen.end()};
}

void reset_probes() {
  State& s = state();
  std::lock_guard lock(s.mutex);
  s.probes.clear();
}

}  // namespace vw::hooks
