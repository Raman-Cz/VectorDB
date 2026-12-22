// Planted bugs and probes. Both exist only in test builds (VW_TEST_HOOKS).
//
// A planted bug is a known mistake that a test can switch on. If no test then fails, the tests
// are too weak. A probe counts how often a rare path ran, so a green run that never reached the
// path is visible.
// Design: docs/DECISIONS.md D24, docs/DESIGN.md section 16.
//
//   if (!VW_PLANT("log.skip_sync")) VW_TRY(file.sync());
//   VW_PROBE("recovery.torn_end");
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vw::hooks {

bool plant_is_on(const char* name);
void set_plant(const std::string& name);  // "" switches all of them off
void hit_probe(const char* name);
uint64_t probe_count(const std::string& name);
std::vector<std::string> seen_plants();  // every planted bug that the program has passed
void reset_probes();

}  // namespace vw::hooks

#if defined(VW_TEST_HOOKS)
#define VW_PLANT(name) (::vw::hooks::plant_is_on(name))
#define VW_PROBE(name) (::vw::hooks::hit_probe(name))
#else
#define VW_PLANT(name) (false)
#define VW_PROBE(name) (static_cast<void>(0))
#endif
