// The real heap during a flush and a merge, against the memory that the budget knows about.
#include <algorithm>
#include <deque>
#include <functional>
#include <random>

#include "engine_test_real_bench.h"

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

}  // namespace

TEST_CASE("a flush and a merge take at most 1.2 times the memory that they reserve") {
  if (heap_in_use() == 0) return;  // a sanitizer changes the heap
  for (const Shape& shape : all_shapes()) {
    CAPTURE(shape.name);
    RealBench bench(128);
    std::mt19937 random(5);
    for (int segment = 0; segment < 8; ++segment) {
      for (int done = 0; done < shape.rows;) {
        std::vector<Row> rows;
        for (; done < shape.rows && rows.size() < 2000; ++done) {
          Row& row = rows.emplace_back();
          row.id = std::to_string(segment) + "/" + std::to_string(done);
          shape.fill(row, random);
        }
        must(bench.put(std::move(rows)));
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
