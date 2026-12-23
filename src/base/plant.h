// Planted bugs and probes. Both exist only in test builds (VW_TEST_HOOKS).
//
// A planted bug is a known mistake that a test can switch on. If no test then fails, the tests
// are too weak. A probe counts how often a rare path ran, so a green run that never reached the
// path is visible. Neither of them throws, so a test in which allocations fail sees only the
// allocations of the real program.
// Design: docs/DECISIONS.md D24, docs/DESIGN.md section 16.
//
//   if (!VW_PLANT("log.skip_sync")) VW_TRY(file.sync());
//   VW_PROBE("recovery.torn_end");
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vw::hooks {

bool plant_is_on(const char* name) noexcept;
void set_plant(const std::string& name);  // "" switches all of them off
void hit_probe(const char* name) noexcept;
uint64_t probe_count(const std::string& name);
// Every planted bug that the program has passed. If a name found no memory, the last entry says how
// many are missing, so a bug never looks as if nobody had reached it.
std::vector<std::string> seen_plants();
uint64_t lost_names();  // of planted bugs and probes that found no memory
void reset_probes();

}  // namespace vw::hooks

#if defined(VW_TEST_HOOKS)
#define VW_PLANT(name) (::vw::hooks::plant_is_on(name))
#define VW_PROBE(name) (::vw::hooks::hit_probe(name))
#else
#define VW_PLANT(name) (false)
#define VW_PROBE(name) (static_cast<void>(0))
#endif
