// The real memory of a backup. The check of the copy must stay in the budget of the source.
#include "engine/backup.h"

#include <algorithm>

#include "engine_test_real_bench.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("the check of a new backup holds one segment in memory, not a second copy of all rows") {
  if (heap_in_use() == 0) return;  // a sanitizer changes the heap
  constexpr uint32_t kDim = 4096;  // 16 KiB for each row
  Options options = manual_options();
  options.memory_budget = uint64_t{64} << 20;
  RealBench bench(kDim, options);
  for (int segment = 0; segment < 4; ++segment) {
    must(bench.put(large_rows(segment * 500, 500, kDim)));
    bench.flush();
  }
  auto hold = must(bench.committer().hold_files(HoldLog::kSynced));
  const uint64_t heap = heap_in_use();
  const uint64_t used = bench.shared.budget->used();
  uint64_t most_heap = heap;
  uint64_t most_used = used;
  bench.fs.watch([&] {
    most_heap = std::max(most_heap, heap_in_use());
    most_used = std::max(most_used, bench.shared.budget->used());
  });
  REQUIRE_OK(backup_files(bench.shared, std::move(hold), bench.folder.path() + "/copy"));
  bench.fs.watch({});
  MESSAGE("all rows: ", used >> 20, " MiB. The backup: real ", (most_heap - heap) >> 20, " MiB, in the budget ", (most_used - used) >> 20, " MiB");
  CHECK(most_heap - heap < used / 2);
  CHECK(most_used - used > used / 5);  // the budget of the source knows it
  CHECK(bench.shared.budget->used() == used);
}
