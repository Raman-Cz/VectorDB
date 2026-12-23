// Merges and purges in normal mode, next to writers, flushes and searches.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <map>
#include <thread>
#include <vector>

#include "engine_test_secret.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

uint64_t segments(const Threaded& t) { return t.db->stats().collections.at("docs").segments; }
bool purged(const Threaded& t, uint64_t target) {
  return becomes_true([&] { return t.db->stats().purged_seq >= target; });
}

double cpu_seconds_of(std::chrono::milliseconds wait) {
  const std::clock_t begin = std::clock();
  std::this_thread::sleep_for(wait);
  return static_cast<double>(std::clock() - begin) / CLOCKS_PER_SEC;
}

}  // namespace

TEST_CASE("merges run without a request, after flushes and after deletes") {
  Threaded t(threaded(1 << 20));
  for (int i = 1; i <= 8; ++i) {
    must(t.db->put("docs", {numbered_row("r" + std::to_string(i), i)}));
    must(t.db->flush());
  }
  CHECK(becomes_true([&] { return segments(t) == 1; }));
  must(t.db->remove("docs", {"r1", "r2"}));  // no flush follows
  CHECK(becomes_true([&] { return t.db->stats().collections.at("docs").deleted_rows == 0; }));
  CHECK(t.db->stats().collections.at("docs").rows == 6);
  const std::string before = contents(*t.db);
  t.open();
  CHECK(contents(*t.db) == before);
}

TEST_CASE("purges end while many threads write and delete") {
  Threaded t(threaded(20'000));
  std::atomic<bool> stop{false};
  std::atomic<int> faults{0};
  std::vector<std::thread> threads;
  for (int w = 0; w < 3; ++w) {
    threads.emplace_back([&, w] {
      for (int i = 0; !stop; ++i) {
        const std::string id = std::to_string(w) + "/" + std::to_string(i % 40);
        if (!t.db->put("docs", {numbered_row(id, i)}, Durability::kOs).ok()) ++faults;
        if (i % 3 == 0 && !t.db->remove("docs", {id}, Durability::kOs).ok()) ++faults;
      }
    });
  }
  threads.emplace_back([&] {
    SearchRequest search;
    search.text = "all";
    while (!stop) {
      if (!t.db->search("docs", search).ok()) ++faults;
    }
  });
  for (int i = 0; i < 5; ++i) {
    CAPTURE(i);
    must(t.db->put("docs", {secret_row()}));
    must(t.db->flush());
    must(t.db->remove("docs", {"secretid"}));
    CHECK(purged(t, must(t.db->purge())));
    // The other rows change all the time, so only these bytes are surely gone.
    const std::vector<std::string> names = must(t.fs.list("db"));
    for (const std::string& name : names) {
      const Bytes content = t.fs.content("db/" + name).value_or(Bytes());
      CHECK(std::ranges::search(content, secrets().at("text")).empty());
      CHECK(std::ranges::search(content, secrets().at("vector")).empty());
    }
  }
  stop = true;
  for (std::thread& thread : threads) thread.join();
  CHECK(faults == 0);
  CHECK(purged(t, must(t.db->purge())));
  CHECK(t.db->stats().collections.at("docs").deleted_rows == 0);
  const std::string before = contents(*t.db);
  t.open();
  CHECK(contents(*t.db) == before);
}

TEST_CASE("a power cut or a failed sync while threads write, merge and purge") {
  int purges = 0;
  for (uint64_t seed = seed_or(1), end = seed + 16; seed < end; ++seed) {
    CAPTURE(seed);
    Threaded t(threaded(3'000), seed);
    must(t.db->put("docs", {secret_row(), numbered_row("other", 1)}));
    must(t.db->flush());
    const uint64_t deleted = must(t.db->remove("docs", {"secretid"})).seq;
    if (seed % 4 < 2) CHECK(purged(t, must(t.db->purge())));  // so that the fault follows a complete purge
    const uint64_t at = t.fs.operations() + 20 + seed * 37;
    if (seed % 2 == 0) {
      t.fs.crash_at(at);
    } else {
      t.fs.fail_sync_at(at);
    }
    std::vector<std::thread> threads;
    std::atomic<uint64_t> confirmed{0};
    std::map<std::string, int> last;  // only the one writer uses it
    std::string unknown;
    std::atomic<bool> done{false};
    threads.emplace_back([&] {
      for (int i = 0; i < 5'000 && unknown.empty(); ++i) {
        const std::string id = "r" + std::to_string(i % 7);
        const auto put = t.db->put("docs", {numbered_row(id, i)});
        if (put.ok()) {
          last[id] = i;
          confirmed = put->seq;
        } else {
          unknown = id;
        }
      }
      done = true;
    });
    uint64_t seen = t.db->stats().purged_seq;
    threads.emplace_back([&] {
      while (!done && t.db->purge().ok()) {
        static_cast<void>(t.db->merge());
        seen = t.db->stats().purged_seq;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
    for (std::thread& thread : threads) thread.join();
    t.power_cut();
    if (seen >= deleted) {
      ++purges;
      check_gone(t.fs);
    }
    t.open();
    CHECK(t.db->stats().seq >= confirmed);
    CHECK(t.db->stats().purged_seq >= seen);
    for (const auto& [id, n] : last) {
      const GetResult got = must(t.db->get("docs", {id}, kAll));
      REQUIRE(got.rows.size() == 1);
      if (id != unknown) CHECK(std::get<int64_t>(got.rows[0].metadata.at("n").data) == n);
    }
    CHECK(purged(t, must(t.db->purge())));
    check_gone(t.fs);
  }
  CHECK(purges >= 8);
}

TEST_CASE("a close during merges and purges ends them") {
  for (int round = 0; round < 20; ++round) {
    CAPTURE(round);
    Threaded t(threaded(1), static_cast<uint64_t>(round));
    for (int i = 0; i < 12; ++i) must(t.db->put("docs", {numbered_row("r" + std::to_string(i % 5), i)}));
    must(t.db->purge());
    std::this_thread::sleep_for(std::chrono::microseconds(200 * round));
    const std::string before = contents(*t.db);
    REQUIRE_OK(t.db->close());
    t.open();
    CHECK(contents(*t.db) == before);
  }
}

TEST_CASE("a database without work takes no processor time") {
  Threaded t(threaded(1 << 20));
  must(t.db->put("docs", {numbered_row("a", 1), numbered_row("b", 1), numbered_row("c", 1)}));
  must(t.db->flush());
  must(t.db->remove("docs", {"a"}));
  CHECK(purged(t, must(t.db->purge())));
  SUBCASE("ready") {}
  SUBCASE("read-only") {
    t.fs.fail_sync_at(t.fs.operations() + 2);
    CHECK_FALSE(t.db->put("docs", {numbered_row("d", 1)}).ok());
    CHECK(t.db->stats().read_only);
  }
  CHECK(cpu_seconds_of(std::chrono::milliseconds(400)) < 0.1);
}
