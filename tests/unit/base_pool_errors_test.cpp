// Failed allocations in the thread pool and in the test hooks. The caller of parallel_for gets the
// exception, and nobody uses `body` after that. The hooks throw nothing.
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "base/plant.h"
#include "base/thread_pool.h"
#include "failing_new.h"
#include "test_util.h"

using namespace vw;
using namespace vw::test;

namespace {

void wait_for(const std::atomic<bool>& flag) {
  while (!flag) std::this_thread::yield();
}

}  // namespace

TEST_CASE("a failed piece on a pool thread reaches the caller, and the pool works on") {
  ThreadPool pool(3);
  const std::thread::id caller = std::this_thread::get_id();
  for (int round = 0; round < 20; ++round) {
    std::atomic<bool> failed{false};
    const auto body = [&](uint64_t, uint64_t) {
      if (std::this_thread::get_id() == caller) return wait_for(failed);
      failed = true;
      throw std::bad_alloc();
    };
    CHECK_THROWS_AS(pool.parallel_for(1'000'000, 1, body), std::bad_alloc);
    std::atomic<uint64_t> sum{0};
    pool.parallel_for(1000, 7, [&](uint64_t begin, uint64_t end) { sum += end - begin; });
    CHECK(sum == 1000);
  }
}

TEST_CASE("after a failed piece on the calling thread, parallel_for waits for the other threads") {
  std::atomic<int> inside{0};
  std::atomic<bool> other_is_inside{false};
  const std::thread::id caller = std::this_thread::get_id();
  const auto body = [&](uint64_t, uint64_t) {
    if (std::this_thread::get_id() == caller) {
      wait_for(other_is_inside);
      throw std::bad_alloc();
    }
    ++inside;
    other_is_inside = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    --inside;
  };
  ThreadPool pool(1);  // after `body`: its destructor waits for the thread, also after a mistake
  CHECK_THROWS_AS(pool.parallel_for(2, 1, body), std::bad_alloc);
  CHECK(inside == 0);
}

TEST_CASE("no piece is handed out after a failed one") {
  ThreadPool pool(0);
  int pieces = 0;
  const auto body = [&](uint64_t, uint64_t) {
    if (++pieces == 4) throw std::bad_alloc();
  };
  CHECK_THROWS_AS(pool.parallel_for(100, 10, body), std::bad_alloc);
  CHECK(pieces == 4);
}

TEST_CASE("a pool that cannot start all its threads ends those that run, and passes the error on") {
  int failed = 0;
  for (int64_t number = 1; number < 1000; ++number) {
    FailingNew one(number);
    try {
      const ThreadPool pool(3);
    } catch (const std::bad_alloc&) {
      ++failed;
    }
    if (!FailingNew::happened()) break;
  }
  CHECK(failed >= 4);  // the list, and something for each thread
}

#if defined(VW_TEST_HOOKS)
TEST_CASE("the test hooks never throw, and a name that found no memory is counted") {
  const uint64_t before = hooks::lost_names();
  static_cast<void>(hooks::plant_is_on("a planted bug that was seen before"));
  hooks::hit_probe("a probe that was seen before");
  {
    const FailingNew all(1, INT64_MAX);
    CHECK_FALSE(hooks::plant_is_on("a planted bug that was seen before"));  // needs no memory
    hooks::hit_probe("a probe that was seen before");
  }
  CHECK(hooks::lost_names() == before);
  CHECK(hooks::probe_count("a probe that was seen before") == 2);
  bool is_on = true;
  {
    const FailingNew all(1, INT64_MAX);
    is_on = hooks::plant_is_on("a planted bug with a long name, seen without memory");
    hooks::hit_probe("a probe with a long name, seen without memory");
  }
  CHECK_FALSE(is_on);
  CHECK(hooks::lost_names() == before + 2);
  CHECK(hooks::seen_plants().back() == "(" + std::to_string(before + 2) + " times a name found no memory)");
  CHECK(hooks::probe_count("a probe with a long name, seen without memory") == 0);
}
#endif
