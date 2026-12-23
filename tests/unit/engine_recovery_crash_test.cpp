// The disk stops at each operation of a workload, and at each operation of the open after it.
#include <algorithm>
#include <random>
#include <utility>

#include "engine_test_history.h"

using namespace vw;
using namespace vw::test;

namespace {

Options tiny_memtable() {
  Options options = manual_options();
  options.flush_bytes = 1;
  return options;
}

// Requests without any flush, so that the log is long and an open has much to do.
std::vector<Action> log_only_actions() {
  constexpr Durability kOs = Durability::kOs;
  return {create_action(), put_action("a", 1), put_action("b", 1, kOs), flush_action(), put_action("a", 2, kOs),
          remove_action("b", kOs), put_action("c", 3), set_action("a", 4, kOs), put_action("b", 5, kOs),
          create_action("other"), remove_where_action(5), put_action("b", 6, kOs)};
}

void stop_machine(Machine& m, bool cut_power) {
  if (cut_power) {
    m.power_cut();
  } else {
    m.process_kill();
  }
}

}  // namespace

TEST_CASE("after a crash at any operation, the next open finds every confirmed request") {
  for (const auto& [actions, options] : {std::pair{crossing_actions(), tiny_memtable()}, {log_only_actions(), manual_options()}}) {
    History history(actions, options);
    for (uint64_t seed = 0; seed < 7; ++seed) {  // what survives a power cut is random
      const bool cut_power = seed != 0;
      for (uint64_t n = 1; n <= history.operations(); ++n) {
        CAPTURE(seed);
        CAPTURE(n);
        Machine m(History::kSeed + seed, options);
        m.fs.crash_at(n);
        const Known known = history.play(m);
        stop_machine(m, cut_power);
        REQUIRE_OK(m.open());
        history.check(m, known, cut_power ? known.safe : known.written);
        // It is alive, and a second open finds the same.
        const std::string before = contents(*m.db);
        REQUIRE_OK(m.db->flush().status());
        REQUIRE_OK(m.open());
        CHECK(contents(*m.db) == before);
      }
    }
  }
}

TEST_CASE("a crash at any operation of an open changes nothing, again and again") {
  for (const auto& [actions, options] : {std::pair{crossing_actions(), tiny_memtable()}, {log_only_actions(), manual_options()}}) {
    History history(actions, options);
    for (const bool cut_power : {true, false}) {
      for (uint64_t n = 1; n <= history.operations(); ++n) {
        CAPTURE(cut_power);
        CAPTURE(n);
        Machine m(History::kSeed, options);
        m.fs.crash_at(n);
        const Known known = history.play(m);
        stop_machine(m, cut_power);
        // Each open gets one operation further than the last one.
        bool opened = false;
        for (uint64_t more = 1; !opened; ++more) {
          REQUIRE(more < 200);
          m.fs.crash_at(m.fs.operations() + more);
          opened = m.open().ok();
          if (!opened) stop_machine(m, cut_power || more % 3 == 0);
        }
        stop_machine(m, false);
        REQUIRE_OK(m.open());
        // A kill keeps what was written, but the power cuts that came later do not.
        history.check(m, known, known.safe);
      }
    }
  }
}

TEST_CASE("a kill, and then a power cut at any operation of the next open") {
  // The open reads requests that are only in the cache of the OS. What it writes must not depend on
  // them before they are safe.
  History history(log_only_actions(), manual_options());
  for (uint64_t first = 1; first <= history.operations(); ++first) {
    for (uint64_t more = 1;; ++more) {
      REQUIRE(more < 200);
      CAPTURE(first);
      CAPTURE(more);
      Machine m(first + more, history.options());
      m.fs.crash_at(first);
      const Known known = history.play(m);
      m.process_kill();
      m.fs.crash_at(m.fs.operations() + more);
      const bool opened = m.open().ok();
      m.power_cut();
      REQUIRE_OK(m.open());
      history.check(m, known, known.safe);
      if (opened) break;
    }
  }
}

TEST_CASE("A2-3: after a failed sync or write of the log, nothing is written, published or deleted") {
  History history(crossing_actions(), tiny_memtable());
  int ended = 0;
  for (const bool sync : {true, false}) {
    for (uint64_t n = 1; n <= history.operations(); ++n) {
      CAPTURE(sync);
      CAPTURE(n);
      Machine m(History::kSeed, history.options());
      if (sync) {
        m.fs.fail_sync_at(n);
      } else {
        m.fs.fail_write_at(n);
      }
      const Known known = history.play(m);
      if (known.failed_action.empty()) continue;  // this operation was something else
      if (m.db != nullptr && !m.db->stats().error.ok()) {  // the close has failed, and only said so
        const std::vector<Code> clear = {Code::kIoError, Code::kReadOnly, Code::kResourceExhausted};
        CHECK(std::ranges::find(clear, known.failure.code()) != clear.end());
      } else if (m.db != nullptr && m.db->stats().read_only) {
        ++ended;
        CAPTURE(known.failed_action);
        const std::string before = contents(*m.db);
        const uint64_t operations = m.fs.operations();
        CHECK_FALSE(m.db->stats().read_only_reason.empty());
        if (m.db->stats().collections.contains("docs")) CHECK_CODE(m.db->put("docs", {}).status(), Code::kReadOnly);
        CHECK_CODE(m.db->remove("docs", {"a"}).status(), Code::kReadOnly);
        CHECK_CODE(m.db->create_collection(docs_spec("new")).status(), Code::kReadOnly);
        if (m.db->stats().flushed_seq < m.db->stats().seq) CHECK_CODE(m.db->flush().status(), Code::kReadOnly);
        CHECK(m.db->possible_steps().empty());
        CHECK(contents(*m.db) == before);  // reads go on
        CHECK_CODE(m.db->close(), Code::kReadOnly);
        CHECK(m.fs.operations() == operations);
        // The request may be in the log; a step of the background work failed; or an earlier step
        // had failed, and this request is surely not in the log.
        const std::vector<Code> clear = {Code::kOutcomeUnknown, Code::kIoError, Code::kReadOnly};
        CAPTURE(known.failure.to_string());
        CHECK(std::ranges::find(clear, known.failure.code()) != clear.end());
      }
      m.power_cut();
      REQUIRE_OK(m.open());
      history.check(m, known, known.safe);
    }
  }
  CHECK(ended > 60);
}

TEST_CASE("a failed read changes nothing, and the next try works") {
  // Decisions 11 and 40 of docs/reviews/open-questions-checker.md.
  const std::vector<Action> actions = crossing_actions();
  uint64_t reads = 0;
  std::string expected;
  {
    Machine m(History::kSeed, tiny_memtable());
    REQUIRE_OK(m.open());
    for (const Action& action : actions) REQUIRE_OK(action.run(m));
    reads = m.fs.reads();
    expected = contents(*m.db);
  }
  int failed = 0;
  for (uint64_t n = 1; n <= reads; ++n) {
    CAPTURE(n);
    Machine m(History::kSeed, tiny_memtable());
    m.fs.fail_read_at(n);
    const auto check = [&](const Status& status) {
      if (status.ok()) return true;
      ++failed;
      CHECK_CODE(status, Code::kIoError);
      if (m.db != nullptr) CHECK_FALSE(m.db->stats().read_only);
      return false;
    };
    if (!check(m.open())) REQUIRE_OK(m.open());
    for (const Action& action : actions) {
      CAPTURE(action.name);
      // "close and open" closes the old database first. Its second run opens the folder only.
      if (!check(action.run(m))) REQUIRE_OK(m.db == nullptr ? m.open() : action.run(m));
    }
    CHECK(contents(*m.db) == expected);
    REQUIRE_OK(m.db->flush().status());
    History::check_files(m);
  }
  CHECK(failed > 20);
}

TEST_CASE("random workloads: a crash at a random operation, and another one during the open") {
  for (uint64_t seed = seed_or(1), end = seed + 150; seed < end; ++seed) {
    CAPTURE(seed);
    std::mt19937_64 random(seed);
    const auto pick = [&](uint64_t bound) { return static_cast<int>(random() % bound); };
    std::vector<Action> actions = {create_action()};
    for (int i = 0; i < 40; ++i) {
      const std::string id(1, static_cast<char>('a' + pick(5)));
      const Durability level = pick(3) == 0 ? Durability::kDisk : Durability::kOs;
      switch (pick(9)) {
        case 0: case 1: case 2: actions.push_back(put_action(id, i, level)); break;
        case 3: actions.push_back(set_action(id, i, level)); break;
        case 4: actions.push_back(remove_action(id, level)); break;
        case 5: actions.push_back(pick(3) == 0 ? purge_action() : flush_action()); break;
        case 6: if (pick(4) == 0) actions.push_back(reopen_action()); break;
        case 7:
          if (pick(4) == 0) {
            actions.push_back(drop_action());
            actions.push_back(create_action());
          }
          break;
        default:
          // A step that is possible now, whatever it is.
          actions.push_back({"any step", [i](Machine& m) {
                               const std::vector<Step> steps = m.db->possible_steps();
                               return steps.empty() ? Status() : m.db->run_step(steps[static_cast<size_t>(i) % steps.size()]);
                             }});
      }
    }
    Options options = manual_options();
    options.log_flush_bytes = 6 * 8192;  // a flush starts by itself after some requests
    // A put can be refused because two memtables wait. Then the test runs a flush, as a user would.
    for (Action& action : actions) {
      action.run = [run = action.run](Machine& m) {
        const Status status = run(m);
        if (status.code() != Code::kResourceExhausted) return status;
        VW_TRY(m.db->flush().status());
        return run(m);
      };
    }
    History history(actions, options);
    for (int round = 0; round < 8; ++round) {
      Machine m(History::kSeed, options);
      const uint64_t n = 1 + random() % history.operations();
      CAPTURE(n);
      m.fs.crash_at(n);
      const Known known = history.play(m);
      const bool cut_power = pick(3) != 0;
      stop_machine(m, cut_power);
      m.fs.crash_at(m.fs.operations() + 1 + random() % 30);
      static_cast<void>(m.open());
      stop_machine(m, cut_power);
      REQUIRE_OK(m.open());
      history.check(m, known, cut_power ? known.safe : known.written);
    }
  }
}
