// The engine at its limits: requests that are too large, a full disk and a full memory budget. It
// refuses in time, and it goes on when there is space again (docs/DESIGN.md sections 4 and 8).
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "engine/committer.h"
#include "engine/request_memory.h"
#include "engine_test_gate.h"
#include "engine_test_secret.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

CollectionSpec wide_spec(const std::string& name = "docs") {
  CollectionSpec spec = docs_spec();
  spec.name = name;
  spec.vectors = {{"v", 256, Metric::kDot, ""}};
  return spec;
}

// 20 rows with about 20 KiB of vectors together.
std::vector<Row> wide_rows(int part) {
  std::vector<Row> rows;
  for (int i = 0; i < 20; ++i) {
    rows.push_back({std::to_string(part) + "/" + std::to_string(i), {{"v", std::vector<float>(256, 1.0F + static_cast<float>(i))}}, {}, {}});
  }
  return rows;
}

bool run_flushes(Database& db) {
  bool ran = false;
  for (; possible(db, Step::kFlushBuild); ran = true) {
    REQUIRE_OK(db.run_step(Step::kFlushBuild));
    REQUIRE_OK(db.run_step(Step::kFlushPublish));
  }
  return ran;
}

// Puts rows until one is refused, and returns that answer. With flushes, it goes on until no flush
// makes room any more.
Status fill(Database& db, bool with_flushes) {
  for (int part = 0; part < 100'000; ++part) {
    const Status status = db.put("docs", wide_rows(part), Durability::kOs).status();
    const bool more_room = with_flushes && run_flushes(db);
    if (!status.ok() && !more_room) return status;
  }
  return {};
}

Options small_budget(Options options) {
  options.memory_budget = 4 << 20;
  return options;
}

Status refuse_new_logs(const std::string& what, const std::string& path) {
  if (what == "create" && path.ends_with(".wal")) return {Code::kResourceExhausted, "the test has a full disk"};
  return {};
}

}  // namespace

TEST_CASE("a set that is too large stops as soon as it passes the limit") {
  constexpr int kRows = 24;  // 96 MiB of text; the limit is 64 MiB
  Options options = manual_options();
  options.memory_budget = uint64_t{4} << 30;
  options.flush_bytes = options.log_flush_bytes = uint64_t{1} << 40;
  DocsMachine m(1, options);
  std::vector<RowChange> changes;
  for (int i = 0; i < kRows; ++i) {
    must(m.db->put("docs", {{"r" + std::to_string(i), {}, {{"body", std::string(4 << 20, ' ')}}, {}}}, Durability::kOs));
    changes.push_back({"r" + std::to_string(i), {}, {}, {{"n", value(7)}}});
  }
  must(m.db->flush());
  uint64_t before = m.fs.reads();
  must(m.db->set("docs", {changes[0]}, Durability::kOs));
  const uint64_t reads_of_one = m.fs.reads() - before;
  REQUIRE(reads_of_one > 0);
  must(m.db->flush());

  before = m.fs.reads();
  const uint64_t operations = m.fs.operations();
  const Status refused = m.db->set("docs", changes).status();
  CHECK_CODE(refused, Code::kTooLarge);
  CHECK(m.fs.reads() - before <= 16 * reads_of_one);
  CHECK(m.fs.operations() == operations);
  CHECK(m.number_of("r0") == 7);
  must(m.db->set("docs", {changes[1]}, Durability::kOs));  // the next one works
}

TEST_CASE("after a full disk, a flush is tried once per second, and puts work again when there is space") {
  GateMachine m(small_budget(manual_options()), wide_spec());
  int tries = 0;
  m.fs.set([&](const std::string& what, const std::string& path) {
    const Status status = refuse_new_logs(what, path);
    tries += status.ok() ? 0 : 1;
    return status;
  });
  CHECK_CODE(fill(*m.db, false), Code::kResourceExhausted);
  CHECK(tries == 1);
  const auto put = [&] { return m.db->put("docs", wide_rows(0), Durability::kOs).status(); };
  for (int i = 0; i < 5; ++i) CHECK_CODE(put(), Code::kResourceExhausted);
  CHECK(tries == 1);
  for (int second = 2; second < 5; ++second) {
    m.clock.advance(kRetryAfterMs);
    CHECK_CODE(put(), Code::kResourceExhausted);
    CHECK(tries == second);
  }
  m.fs.open_all();
  m.clock.advance(kRetryAfterMs);
  CHECK_CODE(put(), Code::kResourceExhausted);  // it starts the flush
  REQUIRE(possible(*m.db, Step::kFlushBuild));
  REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
  REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
  REQUIRE_OK(put());
}

TEST_CASE("with threads, puts work again by themselves after a full disk") {
  Options options = small_budget(threaded(64 << 20));
  GateMachine m(options, wide_spec());
  m.fs.set(refuse_new_logs);
  CHECK_CODE(fill(*m.db, false), Code::kResourceExhausted);
  static_cast<void>(m.db->put("docs", wide_rows(0), Durability::kOs));
  m.fs.open_all();
  // The first refused put comes from the caller. After that, nobody asks for a flush.
  CHECK(becomes_true([&] { return m.db->stats().flushed_seq > 0 && m.db->stats().waiting_memtables == 0 && m.db->stats().collections.at("docs").segments > 0; }));
  REQUIRE_OK(m.db->put("docs", wide_rows(0), Durability::kOs).status());
}

TEST_CASE("the memory of a dropped collection comes back when puts need it") {
  for (const bool in_segments : {false, true}) {
    CAPTURE(in_segments);
    Options options = small_budget(manual_options());
    options.flush_bytes = in_segments ? 256 << 10 : 64 << 20;
    GateMachine m(options, wide_spec());
    must(m.db->create_collection(wide_spec("other")));
    CHECK_CODE(fill(*m.db, in_segments), Code::kResourceExhausted);
    must(m.db->drop_collection("docs"));
    int refused = 0;
    for (int part = 0; part < 40; ++part) {  // 1.6 MiB, much more than a full budget has left
      Status put = m.db->put("other", wide_rows(part), Durability::kOs).status();
      for (int tries = 0; tries < 3 && !put.ok(); ++tries, ++refused) {
        run_flushes(*m.db);
        put = m.db->put("other", wide_rows(part), Durability::kOs).status();
      }
      REQUIRE_OK(put);
    }
    if (in_segments) CHECK(refused > 0);  // otherwise this test shows nothing
  }
}

TEST_CASE("with a full budget, one request at a time goes on without room, from its first word to its answer") {
  constexpr int kClients = 16;
  constexpr int kRounds = 5;
  SimFs fs(1);
  SimRandom random(1);
  Env env{fs, real_env().clock, random};
  Shared shared(env, "db", small_budget(threaded(1 << 20)));
  const Reservation all = shared.budget->force(shared.budget->limit());
  std::atomic<int> inside{0};
  std::atomic<int> most{0};
  std::atomic<int> had_room{0};
  std::vector<std::thread> clients;
  for (int i = 0; i < kClients; ++i) {
    clients.emplace_back([&] {
      for (int round = 0; round < kRounds; ++round) {
        RequestMemory memory(shared);
        memory.before_row(100, 0);
        const int now = ++inside;
        for (int seen = most; now > seen && !most.compare_exchange_weak(seen, now);) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));  // it cuts its words
        memory.after_row(500, 100);
        memory.before_row(100, 0);  // a second row needs no second turn
        memory.after_row(500, 100);
        had_room += memory.for_memtable().bytes() > 0 ? 1 : 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));  // it waits for its answer
        --inside;
      }
    });
  }
  for (std::thread& client : clients) client.join();
  CHECK(most == 1);
  CHECK(had_room == 0);
  CHECK(shared.budget->used() == shared.budget->limit());
}

TEST_CASE("the bytes of answered calls leave the queue, so writers never wait for ever") {
  Options options = threaded(16 << 20);
  GateMachine m(options);
  const std::string text(4 << 20, ' ');
  constexpr int kPuts = 24;  // each counts as 8 MiB, and the queue takes 128 MiB
  std::atomic<int> done{0};
  std::thread writer([&] {
    for (int i = 0; i < kPuts; ++i) {
      if (!m.db->put("docs", {{"r" + std::to_string(i % 3), {}, {{"body", text}}, {}}}, Durability::kOs).ok()) return;
      ++done;
    }
  });
  CHECK(becomes_true([&] { return done == kPuts; }));
  static_cast<void>(m.db->close());  // after a mistake, it ends the wait
  writer.join();
}
