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

TEST_CASE("an open after the beginning of a close waits, and gives a database that works") {
  Threaded t(threaded(1 << 20));
  for (int round = 0; round < 100; ++round) {
    CAPTURE(round);
    must(t.db->put("docs", {numbered_row("a", round)}));
    const std::shared_ptr<Database> old = t.db;
    std::thread closer([&] { static_cast<void>(old->close()); });
    while (old->stats().error.ok()) std::this_thread::yield();
    t.db = must(Database::open(t.env, "db", t.options));
    CHECK(t.db != old);
    CHECK(t.db->put("docs", {numbered_row("b", round)}).ok());
    REQUIRE_OK(old->close());  // a second close changes nothing
    CHECK(must(Database::open(t.env, "db", t.options)) == t.db);
    closer.join();
  }
}
