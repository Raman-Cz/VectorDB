// Options that cannot work are refused before the disk is touched.
#include "engine_test_machine.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("an open refuses options with which no put could work") {
  const std::vector<std::pair<std::string, void (*)(Options&)>> wrong = {
      {"flush_bytes", [](Options& options) { options.flush_bytes = 0; }},
      {"log_flush_bytes", [](Options& options) { options.log_flush_bytes = 0; }},
      {"max_segment_rows", [](Options& options) { options.max_segment_rows = 0; }},
      {"memory budget", [](Options& options) { options.memory_budget = kSmallestBudget - 1; }},
  };
  for (const auto& [name, change] : wrong) {
    CAPTURE(name);
    Machine m;
    change(m.options);
    const Status opened = m.open();
    CHECK_CODE(opened, Code::kInvalidArgument);
    CHECK(opened.message().find(name) != std::string::npos);
    CHECK(m.fs.operations() == 0);
  }
}

TEST_CASE("the smallest memory budget is enough for a small database") {
  Options options = manual_options();
  options.memory_budget = kSmallestBudget;
  DocsMachine m(1, options);
  for (int i = 0; i < 10; ++i) m.put("r" + std::to_string(i), i);
  must(m.db->flush());
  m.remove("r3");
  must(m.db->purge());
  for (int i = 0; i < 20 && m.db->stats().purged_seq == 0; ++i) {
    for (const Step step : m.db->possible_steps()) {
      if (step == Step::kLogSync || step == Step::kSeal) continue;
      REQUIRE_OK(m.db->run_step(step));
      break;
    }
  }
  CHECK(m.db->stats().purged_seq > 0);
  m.put("new", 7);
  const std::string before = contents(*m.db);
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
}
