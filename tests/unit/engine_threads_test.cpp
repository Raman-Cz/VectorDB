// Normal mode: the committer and the flush worker have their own threads, and many callers write and
// read at once. The disk is simulated, the clock is the real one.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>

#include "engine_test_machine.h"

using namespace vw;
using namespace vw::test;

namespace {

Options threaded(uint64_t flush_bytes) {
  Options options = manual_options();
  options.manual = false;
  options.flush_bytes = flush_bytes;
  return options;
}

struct Threaded {
  explicit Threaded(const Options& the_options, uint64_t seed = 1) : fs(seed), random(seed), options(the_options) { open(); }
  ~Threaded() { db.reset(); }
  Threaded(const Threaded&) = delete;
  Threaded& operator=(const Threaded&) = delete;
  void open() {
    db.reset();
    db = must(Database::open(env, "db", options));
    if (db->stats().collections.empty()) must(db->create_collection(docs_spec()));
  }
  int64_t segments_made() const {
    const std::vector<std::string> trace = fs.trace();
    return std::ranges::count_if(trace, [](const std::string& line) {
      return line.find("create ") != std::string::npos && line.find(".seg") != std::string::npos;
    });
  }
  SimFs fs;
  SimRandom random;
  Env env{fs, real_env().clock, random};
  Options options;
  std::shared_ptr<Database> db;
};

int number_in(const Row& row) { return static_cast<int>(std::get<int64_t>(row.metadata.at("n").data)); }

template <typename Question>
bool becomes_true(Question question) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (std::chrono::steady_clock::now() < end) {
    if (question()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

struct Write {
  uint64_t seq;
  std::string id;
  int n;
};

}  // namespace

TEST_CASE("many writers and readers on a few rows, while memtables are flushed") {
  Threaded t(threaded(30'000));
  must(t.db->put("docs", {numbered_row("always", 0), numbered_row("twin1", 0), numbered_row("twin2", 0)}));
  constexpr int kWriters = 4;
  constexpr int kRounds = 250;
  std::mutex mutex;  // protects writes
  std::vector<Write> writes;
  std::atomic<int> faults{0};
  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w] {
      for (int i = 1; i <= kRounds; ++i) {
        const int n = w * kRounds + i;
        const std::string id = "r" + std::to_string(i % 3);
        const auto level = i % 4 == 0 ? Durability::kDisk : Durability::kOs;
        std::vector<Row> rows = {numbered_row("always", n), numbered_row("twin1", n), numbered_row("twin2", n), numbered_row(id, n)};
        const auto put = t.db->put("docs", std::move(rows), level);
        if (!put.ok()) ++faults;
        {
          std::lock_guard lock(mutex);
          if (put.ok()) writes.push_back({put->seq, id, n});
        }
        if (i % 10 == 0 && !t.db->set("docs", {{"always", {}, {}, {{"free", value(n)}}}}, Durability::kOs).ok()) ++faults;
        if (i % 25 == 0 && !t.db->remove("docs", {"r" + std::to_string(w)}, Durability::kOs).ok()) ++faults;
      }
    });
  }
  const int64_t files_before = t.segments_made();
  std::atomic<int> looks{0};
  for (int r = 0; r < 2; ++r) {
    threads.emplace_back([&, r] {
      uint64_t last_seq = 0;
      while (!stop) {
        const auto got = t.db->get("docs", {"always", "twin1", "twin2"}, kAll);
        // S10: a row that is replaced again and again is never missing. A request is all or nothing.
        if (!got.ok() || got->rows.size() != 3 || number_in(got->rows[1]) != number_in(got->rows[2])) {
          ++faults;
          continue;
        }
        if (got->seq < last_seq) ++faults;
        last_seq = got->seq;
        ListRequest all;
        const auto listed = t.db->list("docs", all);
        if (!listed.ok() || listed->total != listed->rows.size() || listed->seq < last_seq) ++faults;
        SearchRequest search;
        search.text = "all";
        if (r == 1) search.vector = std::vector<float>{1, 1};
        const auto found = t.db->search("docs", search);
        if (!found.ok() || found->hits.size() < 3) ++faults;
        static_cast<void>(t.db->stats());
        ++looks;
      }
    });
  }
  for (int w = 0; w < kWriters; ++w) threads[static_cast<size_t>(w)].join();
  stop = true;
  for (size_t i = kWriters; i < threads.size(); ++i) threads[i].join();
  CHECK(faults == 0);
  CHECK(looks > 5);
  CHECK(t.segments_made() > files_before + 5);  // several flushes ran, and merges between them
  // The highest seq has won, whoever wrote it.
  const Write last = *std::ranges::max_element(writes, {}, &Write::seq);
  CHECK(number_in(must(t.db->get("docs", {"twin1"}, kAll)).rows.at(0)) == last.n);
  CHECK(writes.size() == kWriters * kRounds);
  must(t.db->flush());
  const Stats stats = t.db->stats();
  CHECK(stats.flushed_seq == stats.seq);
  const std::string before = contents(*t.db);
  t.open();
  CHECK(contents(*t.db) == before);
}

TEST_CASE("a power cut while many threads write loses no confirmed row") {
  for (uint64_t seed = seed_or(1), end = seed + 12; seed < end; ++seed) {
    CAPTURE(seed);
    Threaded t(threaded(8'000), seed);
    t.fs.crash_at(t.fs.operations() + 20 + seed * 23);
    std::mutex mutex;  // protects confirmed and unknown
    std::vector<Write> confirmed;
    std::map<std::string, std::vector<int>> unknown;
    std::atomic<int> wrong_codes{0};
    std::vector<std::thread> threads;
    for (int w = 0; w < 6; ++w) {
      threads.emplace_back([&, w] {
        for (int i = 0; i < 2000; ++i) {
          const int n = w * 10'000 + i;
          const std::string id = "r" + std::to_string(i % 5);
          const auto put = t.db->put("docs", {numbered_row(id, n)});
          std::lock_guard lock(mutex);
          if (put.ok()) {
            confirmed.push_back({put->seq, id, n});
            continue;
          }
          if (put.status().code() == Code::kOutcomeUnknown) {
            unknown[id].push_back(n);
          } else if (put.status().code() != Code::kReadOnly && put.status().code() != Code::kIoError) {
            ++wrong_codes;
          }
          return;
        }
      });
    }
    threads.emplace_back([&] { static_cast<void>(t.db->flush()); });  // it must end too
    for (std::thread& thread : threads) thread.join();
    CHECK(wrong_codes == 0);
    CHECK(t.fs.stopped());
    t.fs.power_cut();
    t.open();
    std::ranges::sort(confirmed, {}, &Write::seq);
    std::map<std::string, int> last;
    for (const Write& write : confirmed) last[write.id] = write.n;
    if (!confirmed.empty()) CHECK(t.db->stats().seq >= confirmed.back().seq);
    for (const auto& [id, n] : last) {
      const GetResult got = must(t.db->get("docs", {id}, kAll));
      REQUIRE(got.rows.size() == 1);
      const int found = number_in(got.rows[0]);
      const std::vector<int>& maybe = unknown[id];
      CHECK((found == n || std::ranges::find(maybe, found) != maybe.end()));
    }
  }
}

TEST_CASE("puts wait while two sealed memtables are flushed, and then they go on") {
  Threaded t(threaded(1));
  std::vector<std::thread> threads;
  std::atomic<int> refused{0};
  for (int w = 0; w < 4; ++w) {
    threads.emplace_back([&, w] {
      for (int i = 0; i < 40; ++i) {
        if (!t.db->put("docs", {numbered_row(std::to_string(w) + "/" + std::to_string(i), i)}).ok()) ++refused;
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  CHECK(refused == 0);
  CHECK(t.db->stats().collections.at("docs").rows == 160);
  must(t.db->flush());
  CHECK(t.db->stats().waiting_memtables == 0);
}

TEST_CASE("a failed sync of a flush ends every caller that waits") {
  // The operations of a flush: the test does not know which thread runs them, so it tries many.
  int read_only = 0;
  for (uint64_t n = 1; n <= 30; ++n) {
    CAPTURE(n);
    Threaded t(threaded(1), n);
    t.fs.fail_sync_at(t.fs.operations() + n);
    std::vector<std::thread> threads;
    std::atomic<int> wrong_codes{0};
    for (int w = 0; w < 4; ++w) {
      threads.emplace_back([&, w] {
        for (int i = 0; i < 30; ++i) {
          const Status put = t.db->put("docs", {numbered_row(std::to_string(w), i)}).status();
          if (put.code() == Code::kReadOnly || put.code() == Code::kOutcomeUnknown) return;
          if (!put.ok()) ++wrong_codes;
        }
      });
    }
    threads.emplace_back([&] { static_cast<void>(t.db->flush()); });
    for (std::thread& thread : threads) thread.join();
    CHECK(wrong_codes == 0);
    if (!t.db->stats().read_only) continue;
    ++read_only;
    const size_t known = t.fs.trace().size();
    CHECK_CODE(t.db->put("docs", {numbered_row("late", 1)}).status(), Code::kReadOnly);
    REQUIRE_OK(t.db->close());
    // The flush worker may be in the middle of its new file, and it ends that file. Nobody publishes
    // it. Nothing else happens: no sync of a log or of the folder, no rename, no delete.
    const std::vector<std::string> trace = t.fs.trace();
    for (size_t i = known; i < trace.size(); ++i) {
      CAPTURE(trace[i]);
      CHECK(trace[i].find(".seg") != std::string::npos);
      CHECK(trace[i].find("remove") == std::string::npos);
    }
    t.fs.power_cut();
    t.open();
  }
  CHECK(read_only > 10);
}

TEST_CASE("a flush that met a full disk runs again by itself") {
  Threaded t(threaded(1 << 20));
  std::vector<Row> rows;
  for (int i = 0; i < 500; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(t.db->put("docs", rows));
  uint64_t used = 0;
  for (const std::string& name : must(t.fs.list("db"))) used += t.fs.content("db/" + name).value_or(Bytes()).size();
  t.fs.set_capacity(used + 24 * 1024);  // enough for a new log, too little for the segment
  CHECK_CODE(t.db->flush().status(), Code::kResourceExhausted);
  CHECK_CODE(t.db->put("docs", {numbered_row("b", 1)}).status(), Code::kResourceExhausted);
  t.fs.set_capacity(uint64_t{1} << 40);
  CHECK(becomes_true([&] { return t.db->put("docs", {numbered_row("b", 2)}).ok(); }));
  CHECK(t.db->stats().flushed_seq >= 2);
}

TEST_CASE("an `os` write is made safe without another call") {
  Threaded t(threaded(1 << 20));
  const uint64_t seq = must(t.db->put("docs", {numbered_row("a", 1)}, Durability::kOs)).seq;
  CHECK(becomes_true([&] { return t.db->stats().durable_seq == seq; }));
  t.fs.power_cut();
  t.open();
  CHECK(t.db->stats().collections.at("docs").rows == 1);
}

TEST_CASE("close ends every call that waits, and the folder is free after it") {
  for (int round = 0; round < 20; ++round) {
    Threaded t(threaded(3'000));
    std::vector<std::thread> threads;
    std::atomic<int> wrong_codes{0};
    std::atomic<int> confirmed{0};
    const std::shared_ptr<Database> db = t.db;
    for (int w = 0; w < 4; ++w) {
      threads.emplace_back([&, w] {
        for (int i = 0;; ++i) {
          const Status put = db->put("docs", {numbered_row(std::to_string(w) + "/" + std::to_string(i), i)}).status();
          if (put.ok()) {
            ++confirmed;
            continue;
          }
          if (put.code() != Code::kInvalidArgument) ++wrong_codes;
          return;
        }
      });
    }
    threads.emplace_back([&] { static_cast<void>(db->flush()); });
    std::this_thread::sleep_for(std::chrono::milliseconds(round));
    REQUIRE_OK(db->close());
    t.open();  // while the callers may still be on their way out
    for (std::thread& thread : threads) thread.join();
    CHECK(wrong_codes == 0);
    CHECK(t.db->stats().collections.at("docs").rows == static_cast<uint64_t>(confirmed));
  }
}

TEST_CASE("threads that open and close one folder never find it locked by themselves") {
  SimFs fs(1);
  SimRandom random(1);
  Env env{fs, real_env().clock, random};
  std::atomic<int> faults{0};
  std::vector<std::thread> threads;
  for (int w = 0; w < 4; ++w) {
    threads.emplace_back([&, w] {
      for (int i = 0; i < 40; ++i) {
        auto db = Database::open(env, w % 2 == 0 ? "db" : "db/", threaded(1 << 20));
        if (!db.ok()) {
          ++faults;
          continue;
        }
        const Status created = db.value()->create_collection(docs_spec()).status();
        const Code code = created.code();
        if (!created.ok() && code != Code::kAlreadyExists && code != Code::kInvalidArgument) ++faults;
        if (i % 3 == 0 && !db.value()->close().ok()) ++faults;
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  CHECK(faults == 0);
}

TEST_CASE("A17: a forked child cannot use the database and does not touch its files") {
  TempFolder folder;
  const std::string path = folder.path() + "/db";
  Options options = threaded(1 << 20);
  auto db = must(Database::open(real_env(), path, options));
  must(db->create_collection(docs_spec()));
  must(db->put("docs", {numbered_row("a", 1)}));
  const auto files = must(real_env().fs.list(path));
  const pid_t child = ::fork();
  if (child == 0) {
    int faults = 0;
    if (db->put("docs", {}).status().code() != Code::kInvalidArgument) faults |= 1;
    if (db->get("docs", {"a"}, kAll).status().code() != Code::kInvalidArgument) faults |= 2;
    if (!db->stats().read_only) faults |= 4;
    if (db->close().ok()) faults |= 8;
    // Without threads: the race detector ends a forked child that starts one.
    if (Database::open(real_env(), path, manual_options()).status().code() != Code::kLocked) faults |= 16;
    db.reset();  // it must end, although the threads do not exist here
    ::_exit(faults);
  }
  REQUIRE(child > 0);
  int status = -1;
  REQUIRE(::waitpid(child, &status, 0) == child);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
  CHECK(must(real_env().fs.list(path)) == files);
  must(db->put("docs", {numbered_row("b", 2)}));
  REQUIRE_OK(db->close());
  db = must(Database::open(real_env(), path, options));
  CHECK(db->stats().collections.at("docs").rows == 2);
}
