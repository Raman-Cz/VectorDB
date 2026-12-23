// What stats() and open() show while other threads write, publish or close.
#include <algorithm>
#include <atomic>

#include "engine_test_gate.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("stats never show a durable, flushed or purged seq above the seq, and the epoch stays") {
  Threaded t(threaded(2'000));
  const uint64_t epoch = t.db->stats().epoch;
  std::atomic<bool> ended{false};
  std::atomic<int> wrong{0};
  std::atomic<int> looks{0};
  std::vector<std::thread> readers;
  for (int i = 0; i < 3; ++i) {
    readers.emplace_back([&] {
      while (!ended) {
        const Stats stats = t.db->stats();
        if (std::max({stats.durable_seq, stats.flushed_seq, stats.purged_seq}) > stats.seq || stats.epoch != epoch) ++wrong;
        ++looks;
      }
    });
  }
  for (int i = 0; i < 3'000; ++i) must(t.db->put("docs", {numbered_row(std::to_string(i % 50), i)}, i % 2 == 0 ? Durability::kDisk : Durability::kOs));
  must(t.db->purge());
  ended = true;
  for (std::thread& reader : readers) reader.join();
  CHECK(wrong == 0);
  CHECK(looks > 100);
}
