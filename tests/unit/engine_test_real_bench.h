// The write side on the real disk, for tests that compare the real heap with the memory budget. The
// simulated disk cannot do that, because it keeps every file in the heap.
#pragma once

#include <algorithm>
#include <deque>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "engine/flush.h"
#include "engine/merge.h"
#include "engine/recovery.h"
#include "engine_test_counting_fs.h"
#include "engine_test_heap.h"
#include "engine_test_machine.h"

namespace vw::test {

// Without a Database around it. So a test can look at one build alone.
struct RealBench {
  explicit RealBench(uint32_t dim, const Options& options = manual_options())
      : shared(env, folder.path() + "/db", options), opened(must(open_folder(shared))) {
    CollectionSpec spec = docs_spec();
    spec.vectors[0].dim = dim;
    spec.fields = {{"n", filter::FieldType::kInt}, {"s", filter::FieldType::kString}};
    must(commit(CreateCall{spec}));
  }
  Committer& committer() { return *opened.committer; }
  Result<WriteResult> commit(Call call) {
    Waiting waiting(std::move(call), Durability::kOs);
    auto answer = waiting.answer.get_future();
    std::deque<Waiting*> queue = {&waiting};
    committer().commit(queue);
    return answer.get();
  }
  Result<WriteResult> put(std::vector<Row> rows) {
    const auto view = committer().view().get();
    RequestMemory memory(shared);
    return commit(must(make_put(*view->snapshot.collections.at("docs")->schema, std::move(rows), memory)));
  }
  void flush() {
    REQUIRE_OK(committer().seal_memtable());
    FlushResult built = must(build_flush(shared, committer().oldest_sealed()));
    REQUIRE_OK(committer().publish_flush(built));
  }

  TempFolder folder;
  CountingFs fs{real_env().fs};
  Env env{fs, real_env().clock, real_env().random};
  Shared shared;
  Opened opened;
};

// Looks at each read and write of a file while `work` runs. These are always the same points of the
// work, so the numbers do not depend on the speed of the machine.
inline void check_memory_of(const std::string& what, RealBench& bench, const std::function<void()>& work) {
  const uint64_t heap = heap_in_use();
  const uint64_t used = bench.shared.budget->used();
  uint64_t most_real = 0;
  uint64_t most_said = 0;
  bench.fs.watch([&] {
    most_real = std::max(most_real, std::max(heap_in_use(), heap) - heap);
    most_said = std::max(most_said, bench.shared.budget->used() - used);
  });
  work();
  bench.fs.watch({});
  const double real = static_cast<double>(most_real) / 1048576;
  const double said = static_cast<double>(most_said) / 1048576;
  MESSAGE(what, ": real ", real, " MiB, reserved ", said, " MiB");
  CHECK(real <= said * 1.2 + 0.5);  // half a MiB for buffers that do not grow with the rows
}

}  // namespace vw::test
