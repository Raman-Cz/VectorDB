#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <numeric>
#include <random>
#include <set>
#include <thread>

#include "base/bitmap.h"
#include "base/thread_pool.h"
#include "test_util.h"

using namespace vw;

TEST_CASE("a bitmap agrees with a plain set") {
  std::mt19937_64 random(test::seed_or(2));
  for (uint32_t size : {0U, 1U, 63U, 64U, 65U, 1000U}) {
    CAPTURE(size);
    Bitmap a(size);
    Bitmap b(size);
    std::set<uint32_t> in_a;
    std::set<uint32_t> in_b;
    for (uint32_t i = 0; i < size; ++i) {
      if (random() % 3 == 0) { a.set(i); in_a.insert(i); }
      if (random() % 2 == 0) { b.set(i); in_b.insert(i); }
    }
    CHECK(a.count() == in_a.size());
    Bitmap both = a;
    both &= b;
    Bitmap either = a;
    either |= b;
    Bitmap not_a = a;
    not_a.flip();
    CHECK(not_a.count() == size - in_a.size());
    for (uint32_t i = 0; i < size; ++i) {
      CHECK(both.test(i) == (in_a.contains(i) && in_b.contains(i)));
      CHECK(either.test(i) == (in_a.contains(i) || in_b.contains(i)));
      CHECK(not_a.test(i) == !in_a.contains(i));
    }
    std::vector<uint32_t> seen;
    a.for_each([&](uint32_t i) { seen.push_back(i); });
    CHECK(seen == std::vector<uint32_t>(in_a.begin(), in_a.end()));
    CHECK(Bitmap(size, true).count() == size);
  }
}

TEST_CASE("bitmaps of different sizes stop the process instead of leaving their memory") {
  // Each case runs in a child process, because the right answer is that the process ends.
  const auto signal_of = [](uint32_t left, uint32_t right, bool use_and) {
    const pid_t child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0) {
      std::signal(SIGABRT, SIG_DFL);
      if (std::freopen("/dev/null", "w", stderr) == nullptr) ::_exit(2);
      Bitmap a(left, true);
      const Bitmap b(right, true);
      if (use_and) {
        a &= b;
      } else {
        a |= b;
      }
      ::_exit(0);
    }
    int state = 0;
    REQUIRE(::waitpid(child, &state, 0) == child);
    return WIFSIGNALED(state) ? WTERMSIG(state) : 0;
  };
  for (const bool use_and : {true, false}) {
    CAPTURE(use_and);
    CHECK(signal_of(1000, 1000, use_and) == 0);
    CHECK(signal_of(1000, 10, use_and) == SIGABRT);
    CHECK(signal_of(10, 1000, use_and) == SIGABRT);
    CHECK(signal_of(65, 66, use_and) == SIGABRT);  // the same number of words
  }
}

TEST_CASE("parallel_for covers every number exactly once") {
  for (unsigned workers : {0U, 1U, 4U}) {
    ThreadPool pool(workers);
    for (uint64_t count : {0ULL, 1ULL, 7ULL, 1000ULL}) {
      std::vector<std::atomic<int>> hits(count);
      pool.parallel_for(count, 3, [&](uint64_t begin, uint64_t end) {
        for (uint64_t i = begin; i < end; ++i) ++hits[i];
      });
      for (auto& h : hits) CHECK(h.load() == 1);
    }
  }
}

TEST_CASE("several callers can share one pool, and no part runs after the call returns") {
  ThreadPool pool(3);
  std::atomic<int> wrong{0};
  std::vector<std::thread> callers;
  for (int t = 0; t < 4; ++t) {
    callers.emplace_back([&] {
      for (int round = 0; round < 300; ++round) {
        std::atomic<uint64_t> sum{0};
        std::atomic<bool> returned{false};
        pool.parallel_for(100, 1, [&](uint64_t begin, uint64_t) {
          if (returned) ++wrong;
          sum += begin;
        });
        returned = true;
        if (sum != 4950) ++wrong;
      }
    });
  }
  for (std::thread& t : callers) t.join();
  CHECK(wrong == 0);
}
