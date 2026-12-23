// The real heap during a flush and a merge, against the memory that the budget knows about.
#include <algorithm>
#include <deque>
#include <functional>
#include <random>

#include "engine/flush.h"
#include "engine/merge.h"
#include "engine/recovery.h"
#include "engine_test_counting_fs.h"
#include "engine_test_heap.h"
#include "engine_test_machine.h"

using namespace vw;
using namespace vw::test;

namespace {

struct Shape {
  std::string name;
  int rows;  // in each of the eight segments
  std::function<void(Row&, std::mt19937&)> fill;
};

std::string words(std::mt19937& random, int count, uint32_t different) {
  std::string text;
  for (int i = 0; i < count; ++i) text += "word" + std::to_string(random() % different) + " ";
  return text;
}

std::vector<Shape> all_shapes() {
  const auto vector = [](Row& row, std::mt19937& random) {
    for (int i = 0; i < 128; ++i) row.vectors["v"].push_back(static_cast<float>(random() % 1000) + 1);
  };
  return {
      {"only ids", 30'000, [](Row&, std::mt19937&) {}},
      {"small metadata", 15'000, [](Row& row, std::mt19937& random) {
         row.metadata = {{"n", value(static_cast<int>(random() % 1000))}, {"s", value("tenant" + std::to_string(random() % 50))}};
       }},
      {"long different strings", 8'000, [](Row& row, std::mt19937& random) {
         row.metadata = {{"s", value(std::string(100, 'a') + std::to_string(random()))}};
       }},
      {"vectors", 4'000, vector},
      {"common words", 4'000, [](Row& row, std::mt19937& random) { row.texts["body"] = words(random, 60, 3000); }},
      {"different words", 2'000, [](Row& row, std::mt19937& random) { row.texts["body"] = words(random, 60, 2'000'000'000); }},
      {"long texts", 40, [](Row& row, std::mt19937& random) { row.texts["body"] = words(random, 20'000, 3000); }},
      {"documents", 2'000, [vector](Row& row, std::mt19937& random) {
         vector(row, random);
         row.texts["body"] = words(random, 100, 20'000);
         row.metadata = {{"n", value(static_cast<int>(random() % 1000))}, {"title", value(std::string(200, 't'))}};
       }},
  };
}

// The write side on the real disk, without a Database around it. So a test can look at one build alone.
struct RealBench {
  RealBench() : shared(env, folder.path() + "/db", manual_options()), opened(must(open_folder(shared))) {
    CollectionSpec spec = docs_spec();
    spec.vectors[0].dim = 128;
    spec.fields = {{"n", filter::FieldType::kInt}, {"s", filter::FieldType::kString}};
    commit(CreateCall{spec});
  }
  Committer& committer() { return *opened.committer; }
  void commit(Call call) {
    Waiting waiting(std::move(call), Durability::kOs);
    auto answer = waiting.answer.get_future();
    std::deque<Waiting*> queue = {&waiting};
    committer().commit(queue);
    must(answer.get());
  }
  void put(std::vector<Row> rows) {
    const auto view = committer().view().get();
    RequestMemory memory(shared);
    commit(must(make_put(*view->snapshot.collections.at("docs")->schema, std::move(rows), memory)));
  }

  TempFolder folder;
  CountingFs fs{real_env().fs};
  Env env{fs, real_env().clock, real_env().random};
  Shared shared;
  Opened opened;
};

// Looks at each read and write of a file while `work` runs. These are always the same points of the
// work, so the numbers do not depend on the speed of the machine.
void check_memory_of(const std::string& what, RealBench& bench, const std::function<void()>& work) {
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

}  // namespace

TEST_CASE("a flush and a merge take at most 1.2 times the memory that they reserve") {
  if (heap_in_use() == 0) return;  // a sanitizer changes the heap
  for (const Shape& shape : all_shapes()) {
    CAPTURE(shape.name);
    RealBench bench;
    std::mt19937 random(5);
    for (int segment = 0; segment < 8; ++segment) {
      for (int done = 0; done < shape.rows;) {
        std::vector<Row> rows;
        for (; done < shape.rows && rows.size() < 2000; ++done) {
          Row& row = rows.emplace_back();
          row.id = std::to_string(segment) + "/" + std::to_string(done);
          shape.fill(row, random);
        }
        bench.put(std::move(rows));
      }
      REQUIRE_OK(bench.committer().seal_memtable());
      std::optional<FlushResult> built;
      check_memory_of(shape.name + ", flush", bench, [&] { built = must(build_flush(bench.shared, bench.committer().oldest_sealed())); });
      REQUIRE_OK(bench.committer().publish_flush(*built));
    }
    auto work = bench.committer().next_job();
    REQUIRE(work.has_value());
    std::optional<RewriteResult> merged;
    check_memory_of(shape.name + ", merge", bench, [&] { merged = must(build_rewrite(bench.shared, std::get<Rewrite>(*std::move(work)))); });
    CHECK(merged->segment->entry.row_count == static_cast<uint32_t>(shape.rows) * 8);
  }
}
