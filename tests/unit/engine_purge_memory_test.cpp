// The real memory of a purge that goes above a full budget.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "engine_test_real_bench.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint32_t kDim = 4096;  // 16 KiB for each row

// Puts until the budget refuses one, with a flush after each `rows_in_segment` rows. Returns the rows.
int fill(RealBench& bench, int rows_in_segment) {
  for (int count = 0;; count += 50) {
    const Status put = bench.put(large_rows(count, 50, kDim)).status();
    if (!put.ok() || (count + 50) % rows_in_segment == 0) bench.flush();
    if (put.ok()) continue;
    CHECK_CODE(put, Code::kResourceExhausted);
    return count;
  }
}

bool in_a_file(const std::string& folder, const std::string& text) {
  return std::ranges::any_of(std::filesystem::directory_iterator(folder), [&](const auto& file) {
    std::ifstream in(file.path(), std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), {});
    return bytes.find(text) != std::string::npos;
  });
}

}  // namespace

TEST_CASE("a purge in a full budget of 64 MiB takes at most 1.2 times the memory that the stats show") {
  if (heap_in_use() == 0) return;  // a sanitizer changes the heap
  Options options = manual_options();
  options.memory_budget = uint64_t{64} << 20;
  for (const bool old_search : {false, true}) {
    CAPTURE(old_search);
    // One segment of almost the whole budget, or some segments that a search keeps in memory.
    const int rows_in_segment = old_search ? 1000 : 1'000'000;
    RealBench bench(kDim, options);
    Committer& committer = bench.committer();
    const int rows = fill(bench, rows_in_segment);
    std::vector<std::string> gone;
    for (int row = 7; row < rows; row += rows_in_segment) gone.push_back(large_id(row));
    REQUIRE(gone.size() == (old_search ? 3 : 1));
    std::shared_ptr<const Published> search = old_search ? committer.view().get() : nullptr;
    must(bench.commit(must(make_remove("docs", gone))));
    bench.flush();
    CHECK(in_a_file(bench.shared.folder, gone[0]));

    const uint64_t used = bench.shared.budget->used();
    committer.ask_purge(committer.view().get()->snapshot.seq);
    check_memory_of(old_search ? "a purge beside a search" : "a purge", bench, [&] {
      while (auto work = committer.next_job()) {
        REQUIRE_OK(committer.publish_job(must(build_rewrite(bench.shared, std::get<Rewrite>(*std::move(work))))));
      }
    });
    if (old_search) CHECK(bench.shared.budget->used() > bench.shared.budget->limit());  // two copies of all rows
    search.reset();
    while (committer.has_purge()) {
      REQUIRE(committer.purge_can_go_on());
      REQUIRE_OK(committer.run_purge_step());
    }
    for (const std::string& id : gone) CHECK_FALSE(in_a_file(bench.shared.folder, id));
    CHECK(bench.shared.budget->used() <= used);
  }
}
