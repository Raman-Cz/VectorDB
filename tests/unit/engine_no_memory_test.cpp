// One allocation of the engine fails, for every allocation of a small piece of work. No call may
// throw or wait for ever, no confirmed write may be lost, and none may appear that was refused.
// Design: docs/DESIGN.md section 8, "No memory".
#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "base/plant.h"
#include "engine_test_hungry.h"
#include "engine_test_secret.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

// What a user can see: the number in each row, or nothing if the collection does not exist.
using Rows = std::optional<std::map<std::string, int>>;

Options small_options() {
  Options options = manual_options();
  options.graph_min_rows = 8;
  options.workers = 0;
  return options;
}

// Runs a call of the engine. Only its allocations can fail, never those of the test.
template <typename Call>
auto engine(const Call& call) {
  const Counting on(true);
  return call();
}

struct Hungry {
  explicit Hungry(uint64_t seed) : disk(seed), random(seed) {}
  ~Hungry() { db.reset(); }

  Status open() {
    db.reset();
    auto opened = engine([&] { return Database::open(env, "db", options); });
    if (opened.ok()) db = opened.value();
    return opened.status();
  }

  // Remembers what the answer promises. `after` is the state if the request has worked.
  void note(const Status& answer, Rows after) {
    if (answer.ok()) {
      told = std::move(after);
    } else if (answer.code() == Code::kOutcomeUnknown) {
      perhaps = std::move(after);
    } else {
      note(answer);
    }
  }
  void note(const Status& answer) const {
    CAPTURE(answer.to_string());
    const bool ends_the_writing = answer.code() == Code::kOutcomeUnknown || answer.code() == Code::kReadOnly;
    CHECK((answer.ok() || answer.code() == Code::kResourceExhausted || ends_the_writing));
    if (ends_the_writing) CHECK((db != nullptr && db->stats().read_only));
  }
  Rows with(const std::map<std::string, int>& rows) const {
    Rows out = told;
    for (const auto& [id, n] : rows) out.value()[id] = n;
    return out;
  }
  Rows without(const std::string& id) const {
    Rows out = told;
    out.value().erase(id);
    return out;
  }

  Status create() {
    const CollectionSpec spec = docs_spec();
    const Status status = engine([&] { return db->create_collection(spec); }).status();
    note(status, std::map<std::string, int>());
    return status;
  }
  Status put(const std::map<std::string, int>& rows, Durability level = Durability::kDisk) {
    std::vector<Row> list;
    for (const auto& [id, n] : rows) list.push_back(numbered_row(id, n));
    const Status status = engine([&] { return db->put("docs", std::move(list), level); }).status();
    note(status, with(rows));
    return status;
  }
  Status remove(const std::string& id) {
    const std::vector<std::string> ids = {id};
    const Status status = engine([&] { return db->remove("docs", ids); }).status();
    note(status, without(id));
    return status;
  }
  // Every background step that is possible, until none is left or one fails. The purge waits for the clock.
  Status run_steps() {
    for (int i = 0; i < 100; ++i) {
      const std::vector<Step> steps = engine([&] { return db->possible_steps(); });  // empty without memory
      const auto next = std::ranges::find_if(steps, [](Step step) { return step != Step::kLogSync && step != Step::kSeal; });
      if (next == steps.end()) return {};
      const Status done = engine([&] { return db->run_step(*next); });
      if (done.code() == Code::kInvalidArgument) continue;  // no memory to see that a merge is needed
      VW_TRY(done);
    }
    return {};
  }

  Rows seen() const {
    const Stats stats = db->stats();
    if (!stats.collections.contains("docs")) return std::nullopt;
    std::map<std::string, int> out;
    ListRequest request;
    request.include = kAll;
    request.limit = 1000;
    for (const Row& row : must(db->list("docs", request)).rows) {
      const int n = static_cast<int>(std::get<int64_t>(row.metadata.at("n").data));
      CHECK(describe(row) == describe(numbered_row(row.id, n)));
      out[row.id] = n;
    }
    CHECK(out.size() == stats.collections.at("docs").rows);
    return out;
  }

  // After one failure, the folder is empty again. Without any memory, its files can stay.
  std::string next_target() const { return no_memory_at_all ? "another copy" : "copy"; }
  void check_copy(const std::string& folder) {
    const std::shared_ptr<Database> own = std::exchange(db, must(Database::open(env, folder, options)));
    CHECK(seen() == told);
    db = own;
  }

  SimFs disk;
  HungryFs fs{disk};
  SimClock clock;
  SimRandom random;
  Env env{fs, clock, random};
  Options options = small_options();
  std::shared_ptr<Database> db;
  bool no_memory_at_all = false;
  Rows told;
  std::optional<Rows> perhaps;  // of a request without a clear answer; no other request follows it
};

std::map<std::string, int> many(int first, int count, int n) {
  std::map<std::string, int> rows;
  for (int i = first; i < first + count; ++i) rows["r" + std::to_string(i)] = n + i;
  return rows;
}

struct Work {
  std::string name;
  std::function<void(Hungry&)> prepare;  // with enough memory
  std::function<void(Hungry&)> run;      // one allocation of it fails
};

// The engine only reads, or everything works again as soon as there is memory.
void check_that_it_goes_on(Hungry& m) {
  if (m.db == nullptr) REQUIRE_OK(m.open());
  if (m.db->stats().read_only) return;
  REQUIRE_FALSE(m.perhaps.has_value());
  CHECK(m.seen() == m.told);
  REQUIRE_OK(m.db->flush().status());  // after a failed flush, puts are refused until one has worked
  if (!m.told.has_value()) REQUIRE_OK(m.create());
  REQUIRE_OK(m.put({{"later", 7}}));
  const uint64_t target = must(m.db->purge());
  for (int i = 0; i < 20 && m.db->stats().purged_seq < target; ++i) {
    static_cast<void>(m.run_steps());  // a purge step says why it waits
    m.clock.advance(1000);
  }
  CHECK(m.db->stats().purged_seq >= target);  // so no file is left that nobody knows
  CHECK(m.seen() == m.told);
}

void check_after_reopen(Hungry& m) {
  m.db.reset();
  REQUIRE_OK(m.open());
  const Rows seen = m.seen();
  CHECK((seen == m.told || (m.perhaps.has_value() && seen == *m.perhaps)));
  REQUIRE_OK(m.db->check());
}

struct Count {
  int64_t all = 0;
  int only_reads = 0;
  int unknown = 0;
};

// `times`: how many allocations fail, one after the other.
Count fail_each(const Work& work, int64_t times) {
  Count count;
  CAPTURE(work.name);
  CAPTURE(times);
  for (int64_t number = 1;; ++number) {
    CAPTURE(number);
    REQUIRE(number < 100'000);
    const Counting off(false);
    Hungry m(static_cast<uint64_t>(number));
    m.no_memory_at_all = times > 1;
    work.prepare(m);
    bool happened = false;
    {
      const FailingNew some(number, times);
      work.run(m);
      happened = FailingNew::happened();
    }
    count.only_reads += m.db != nullptr && m.db->stats().read_only ? 1 : 0;
    count.unknown += m.perhaps.has_value() ? 1 : 0;
    check_that_it_goes_on(m);
    check_after_reopen(m);
    if (!happened) return count;
    count.all = number;
  }
}

void ready(Hungry& m) {
  REQUIRE_OK(m.open());
  REQUIRE_OK(m.create());
  REQUIRE_OK(m.put(many(0, 4, 100)));
}

void two_segments(Hungry& m) {
  ready(m);
  REQUIRE_OK(m.db->flush().status());
  REQUIRE_OK(m.put(many(4, 6, 200)));
  REQUIRE_OK(m.db->flush().status());
  REQUIRE_OK(m.remove("r1"));
  REQUIRE_OK(m.put({{"r2", 300}}));
}

}  // namespace

TEST_CASE("failed allocations lose no confirmed write and invent none") {
  const std::vector<Work> all = {
      {"open a new folder", [](Hungry&) {}, [](Hungry& m) { m.note(m.open()); }},
      {"open again after a kill", [](Hungry& m) { two_segments(m); m.disk.process_kill(); m.db.reset(); }, [](Hungry& m) { m.note(m.open()); }},
      {"create a collection", [](Hungry& m) { REQUIRE_OK(m.open()); }, [](Hungry& m) { static_cast<void>(m.create()); }},
      {"put", ready, [](Hungry& m) { static_cast<void>(m.put({{"r1", 500}, {"new", 501}})); }},
      {"put without a sync", ready, [](Hungry& m) { static_cast<void>(m.put({{"r1", 500}, {"new", 501}}, Durability::kOs)); }},
      {"set", ready, [](Hungry& m) {
         const Row row = numbered_row("r1", 500);
         std::vector<RowChange> changes = {{"r1", {{"v", row.vectors.at("v")}}, {{"body", row.texts.at("body")}}, {{"n", value(500)}}}};
         m.note(engine([&] { return m.db->set("docs", std::move(changes)); }).status(), m.with({{"r1", 500}}));
       }},
      {"remove", ready, [](Hungry& m) { static_cast<void>(m.remove("r1")); }},
      {"remove by a filter", ready, [](Hungry& m) {
         const filter::Filter filter = equals("n", value(101));
         m.note(engine([&] { return m.db->remove_where("docs", filter); }).status(), m.without("r1"));
       }},
      {"drop", two_segments, [](Hungry& m) { m.note(engine([&] { return m.db->drop_collection("docs"); }).status(), std::nullopt); }},
      {"flush", two_segments, [](Hungry& m) { m.note(engine([&] { return m.db->flush(); }).status()); }},
      {"merge and graph", two_segments, [](Hungry& m) {
         m.note(engine([&] { return m.db->merge(); }));
         for (int i = 0; i < 2; ++i) m.note(m.run_steps());
       }},
      // One of six rows is too little for a normal rewrite. Only the purge removes it.
      {"purge", [](Hungry& m) { two_segments(m); REQUIRE_OK(m.remove("r5")); }, [](Hungry& m) {
         const auto target = engine([&] { return m.db->purge(); });
         m.note(target.status());
         for (int i = 0; i < 3; ++i) {
           m.note(m.run_steps());
           m.clock.advance(1000);
         }
         if (!target.ok() || m.db->stats().purged_seq < target.value()) return;
         for (const char* gone : {"word101", "word102", "word205"}) CHECK(files_with(m.disk, bytes_of(std::string(gone))).empty());
       }},
      {"read", two_segments, [](Hungry& m) {
         const std::vector<std::string> ids = {"r1", "r2"};
         const filter::Filter filter = equals("n", value(300));
         SearchRequest request;
         request.text = "all";
         m.note(engine([&] { return m.db->get("docs", ids, kAll); }).status());
         m.note(engine([&] { return m.db->list("docs", {}); }).status());
         m.note(engine([&] { return m.db->count_where("docs", filter); }).status());
         m.note(engine([&] { return m.db->search("docs", request); }).status());
         request.vector = std::vector<float>{1, 1};
         m.note(engine([&] { return m.db->search("docs", request); }).status());
         m.note(engine([&] { return m.db->check(); }));
       }},
      {"backup", two_segments, [](Hungry& m) {
         const Status done = engine([&] { return m.db->backup("copy"); });
         if (m.db->stats().read_only) return m.note(done);
         if (!done.ok()) {
           const bool says_what_to_do = done.message().find("Try again") != std::string::npos;
           CHECK((done.code() == Code::kResourceExhausted || says_what_to_do));
           REQUIRE_OK(m.db->backup(m.next_target()));
         }
         m.check_copy(done.ok() ? "copy" : m.next_target());
       }},
      {"salvage", [](Hungry& m) { two_segments(m); REQUIRE_OK(m.db->close()); m.db.reset(); }, [](Hungry& m) {
         const auto done = engine([&] { return salvage(m.env, "db", "copy"); });
         if (!done.ok()) {
           const bool says_what_to_do = done.status().message().find("Try again") != std::string::npos;
           CHECK((done.status().code() == Code::kResourceExhausted || says_what_to_do));
         }
         const SalvageReport report = done.ok() ? done.value() : must(salvage(m.env, "db", m.next_target()));
         CHECK(report.rows == m.told->size());
         m.check_copy(done.ok() ? "copy" : m.next_target());
       }},
      {"close", two_segments, [](Hungry& m) { m.note(engine([&] { return m.db->close(); })); m.db.reset(); }},
  };
  for (const Work& work : all) {
    // One allocation, or all from that one to the end of the work.
    for (const int64_t times : {int64_t{1}, INT64_MAX}) {
      const Count count = fail_each(work, times);
      MESSAGE(work.name << std::string(times == 1 ? ", one of " : ", all after one of ") << count.all << " allocations fails: read-only "
                        << count.only_reads << ", unknown " << count.unknown);
    }
  }
}

// The same with threads. Which allocation fails is then a matter of luck, so there are many rounds.
TEST_CASE("failed allocations in any thread stop no other thread, and no confirmed write is lost") {
  constexpr int kClients = 4;
  constexpr int kRounds = 40;
  std::mt19937_64 numbers(1);
  int only_reads = 0;
  int unknown = 0;
  for (int round = 0; round < kRounds; ++round) {
    CAPTURE(round);
    const Counting off(false);
    Options options = threaded(uint64_t{64} << 10);
    options.graph_min_rows = 20;
    SimFs disk(static_cast<uint64_t>(round));
    HungryFs fs(disk);
    SimRandom random(1);
    Env env{fs, real_env().clock, random};
    auto db = must(Database::open(env, "db", options));
    must(db->create_collection(docs_spec()));
    std::vector<std::map<std::string, int>> told(kClients);
    std::vector<std::map<std::string, int>> perhaps(kClients);
    {
      const FailingNew some(static_cast<int64_t>(numbers() % 20'000), round % 2 == 0 ? 1 : 50);
      std::vector<std::thread> clients;
      for (size_t client = 0; client < kClients; ++client) {
        clients.emplace_back([&, client] {
          const Counting quiet(false);
          for (int i = 0; i < 40; ++i) {
            const std::string id = std::to_string(client) + "-" + std::to_string(i % 25);
            std::vector<Row> rows = {numbered_row(id, i)};
            const Status put = engine([&] { return db->put("docs", std::move(rows)); }).status();
            if (put.ok()) told[client][id] = i;
            if (put.code() == Code::kOutcomeUnknown) perhaps[client][id] = i;
            if (client == 0 && i % 10 == 9) static_cast<void>(engine([&] { return db->flush(); }));
            if (client == 1 && i % 20 == 19) static_cast<void>(engine([&] { return db->purge(); }));
          }
        });
      }
      for (std::thread& client : clients) client.join();
    }
    // With memory, everything works again. A thread can still be busy with its last failure.
    const Status flushed = db->flush().status();
    const Status later = db->put("docs", {numbered_row("later", 1)}).status();
    const Status closed = db->close();
    const bool stopped = closed.code() == Code::kReadOnly;
    only_reads += stopped ? 1 : 0;
    if (!stopped) {
      REQUIRE_OK(flushed);
      REQUIRE_OK(later);
      REQUIRE_OK(closed);
    }
    db.reset();
    db = must(Database::open(env, "db", options));
    for (size_t client = 0; client < kClients; ++client) {
      unknown += static_cast<int>(perhaps[client].size());
      if (!stopped) CHECK(perhaps[client].empty());
      for (int i = 0; i < 25; ++i) {
        const std::string id = std::to_string(client) + "-" + std::to_string(i);
        CAPTURE(id);
        const GetResult got = must(db->get("docs", {id}, kAll));
        const std::optional<int> seen = got.rows.empty() ? std::nullopt : std::optional(static_cast<int>(std::get<int64_t>(got.rows[0].metadata.at("n").data)));
        const auto sure = told[client].find(id);
        const auto other = perhaps[client].find(id);
        const bool as_told = sure == told[client].end() ? !seen.has_value() : seen == sure->second;
        CHECK((as_told || (other != perhaps[client].end() && seen == other->second)));
      }
    }
    REQUIRE_OK(db->check());
  }
  MESSAGE(kRounds << " rounds, then read-only " << only_reads << ", unknown " << unknown);
#if defined(VW_TEST_HOOKS)
  MESSAGE("exceptions in the last net: " << hooks::probe_count("engine.exception_in_the_last_net"));
#endif
  CHECK(only_reads > 0);
  CHECK(only_reads < kRounds);
}
