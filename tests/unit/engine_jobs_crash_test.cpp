// The disk stops, fails or is full at each operation of merges and purges, and of the open after it.
#include <algorithm>
#include <map>
#include <utility>

#include "engine_test_history.h"
#include "engine_test_secret.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr Durability kOs = Durability::kOs;

Action flush_build() { return step_action("flush build", Step::kFlushBuild); }
Action flush_publish() { return step_action("flush publish", Step::kFlushPublish); }
Action merge_build() { return step_action("merge build", Step::kMergeBuild); }
Action merge_publish() { return step_action("merge publish", Step::kMergePublish); }

// A merge of eight segments and two rewrites, with requests and flushes between their steps.
std::vector<Action> merge_actions() {
  std::vector<Action> actions = {create_action()};
  for (int i = 1; i <= 8; ++i) {
    actions.push_back(put_action("r" + std::to_string(i), i, kOs));
    actions.push_back(flush_action());
  }
  for (const Action& action : {
           remove_action("r1", kOs), merge_build(), remove_action("r2", kOs), set_action("r3", 30, kOs), merge_publish(),
           put_action("r4", 40, kOs), flush_action(), merge_build(), put_action("r5", 50, kOs), flush_action(), remove_action("r6", kOs), merge_publish(),
           // The sources of this one go away with their collection.
           create_action("other"), put_action("x", 1, kOs, "other"), put_action("y", 1, kOs, "other"), flush_action()}) {
    actions.push_back(action);
  }
  actions.push_back({"remove other/x", [](Machine& m) { return m.db->remove("other", {"x"}, kOs).status(); }});
  for (const Action& action : {merge_build(), remove_action("r7", kOs), drop_action("other"), flush_action(), merge_publish(), put_action("last", 9, kOs)}) {
    actions.push_back(action);
  }
  return actions;
}

// The secret row is deleted by request 5. Two segments must be rewritten.
constexpr uint64_t kDeletedAt = 5;
std::vector<Action> purge_actions() {
  return {create_action(),
          {"put secret", [](Machine& m) { return m.db->put("docs", {secret_row(), numbered_row("a", 1), numbered_row("b", 2)}, kOs).status(); }},
          flush_action(),
          {"put more", [](Machine& m) { return m.db->put("docs", {numbered_row("c", 1), numbered_row("d", 2)}, kOs).status(); }},
          flush_action(),
          remove_action("c", kOs),
          remove_action("secretid", kOs),
          purge_action(),
          flush_build(),
          flush_publish(),
          merge_build(),
          remove_action("a", kOs),
          merge_publish(),
          merge_build(),
          put_action("e", 5, kOs),
          merge_publish(),
          merge_publish(),  // started
          put_action("f", 6, kOs),
          merge_publish(),  // complete
          put_action("g", 7, kOs)};
}

// Graphs of three segments, next to rewrites, deletes, a dropped field and a dropped collection.
std::vector<Action> graph_actions() {
  const auto put_three = [](const std::string& collection, const std::string& prefix) -> Action {
    return {"put " + prefix, [=](Machine& m) {
              return m.db->put(collection, {numbered_row(prefix + "1", 1), numbered_row(prefix + "2", 2), numbered_row(prefix + "3", 3)}, kOs).status();
            }};
  };
  return {create_action(), put_three("docs", "a"), flush_action(), merge_build(), remove_action("a1", kOs), merge_publish(),
          put_three("docs", "b"), flush_action(),
          merge_build(), merge_publish(),  // the rewrite of the first segment, and its graph goes away
          merge_build(), put_action("b2", 20, kOs), flush_action(), merge_publish(),
          reopen_action(),
          create_action("other"), put_three("other", "x"), put_three("docs", "c"), flush_action(),
          merge_build(), merge_publish(), merge_build(), merge_publish(), merge_build(), drop_action("other"), flush_action(), merge_publish(),
          purge_action(), flush_action(), put_action("last", 9, kOs)};
}

struct Work {
  std::vector<Action> actions;
  Options options;
};
std::vector<Work> all_work() {
  Options graphs = manual_options();
  graphs.graph_min_rows = 2;
  return {{merge_actions(), manual_options()}, {purge_actions(), manual_options()}, {graph_actions(), graphs}};
}

void stop_machine(Machine& m, bool cut_power) {
  if (cut_power) {
    m.power_cut();
  } else {
    m.process_kill();
  }
}

}  // namespace

TEST_CASE("a crash at any operation of merges and purges loses nothing") {
  for (const auto& [actions, options] : all_work()) {
    History history(actions, options);
    for (uint64_t seed = 0; seed < 5; ++seed) {
      const bool cut_power = seed != 0;
      for (uint64_t n = 1; n <= history.operations(); ++n) {
        CAPTURE(seed);
        CAPTURE(n);
        Machine m(History::kSeed + seed, history.options());
        m.fs.crash_at(n);
        const Known known = history.play(m);
        stop_machine(m, cut_power);
        // What was reported as purged is gone now, before any open has cleaned the folder.
        if (known.purged >= kDeletedAt) check_gone(m.fs);
        REQUIRE_OK(m.open());
        history.check(m, known, cut_power ? known.safe : known.written);
        // The background work goes on, and changes nothing that a user sees.
        const std::string before = contents(*m.db);
        run_purge(m, must(m.db->purge()));
        CHECK(contents(*m.db) == before);
        if (m.db->stats().seq >= kDeletedAt) check_gone(m.fs);
        REQUIRE_OK(m.open());
        CHECK(contents(*m.db) == before);
      }
    }
  }
}

TEST_CASE("a crash at any operation of the open after a crash in merges and purges") {
  for (const auto& [actions, options] : all_work()) {
    History history(actions, options);
    for (const bool cut_power : {true, false}) {
      for (uint64_t n = 1; n <= history.operations(); ++n) {
        CAPTURE(cut_power);
        CAPTURE(n);
        Machine m(History::kSeed, history.options());
        m.fs.crash_at(n);
        const Known known = history.play(m);
        stop_machine(m, cut_power);
        bool opened = false;
        for (uint64_t more = 1; !opened; ++more) {
          REQUIRE(more < 200);
          m.fs.crash_at(m.fs.operations() + more);
          opened = m.open().ok();
          if (!opened) stop_machine(m, cut_power || more % 3 == 0);
        }
        stop_machine(m, false);
        REQUIRE_OK(m.open());
        history.check(m, known, known.safe);
      }
    }
  }
}

TEST_CASE("after a failed sync or write of a merge or purge, nothing is written, published or deleted") {
  int ended = 0;
  for (const auto& [actions, options] : all_work()) {
    History history(actions, options);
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
        if (known.failed_action.empty()) continue;
        CAPTURE(known.failed_action);
        const bool is_open = m.db != nullptr && known.failed_action != "close and open";
        if (is_open && m.db->stats().read_only) {
          ++ended;
          const std::string before = contents(*m.db);
          const uint64_t operations = m.fs.operations();
          CHECK_CODE(m.db->merge(), Code::kReadOnly);
          CHECK_CODE(m.db->purge().status(), Code::kReadOnly);
          CHECK_CODE(m.db->run_step(Step::kMergePublish), Code::kReadOnly);
          CHECK(m.db->possible_steps().empty());
          CHECK(contents(*m.db) == before);
          CHECK_CODE(m.db->close(), Code::kReadOnly);
          CHECK(m.fs.operations() == operations);
        }
        m.power_cut();
        if (known.purged >= kDeletedAt) check_gone(m.fs);
        REQUIRE_OK(m.open());
        history.check(m, known, known.safe);
      }
    }
  }
  CHECK(ended > 60);
}

TEST_CASE("a full disk stops merges and purges, and they end when there is space again") {
  constexpr uint64_t kWholeDisk = uint64_t{1} << 40;
  std::map<std::string, int> ends;
  for (uint64_t extra = 0; extra < 60 * 1024; extra += 1024) {
    for (uint64_t seed = 1; seed <= 6; ++seed) {
      CAPTURE(extra);
      CAPTURE(seed);
      DocsMachine m(seed);
      for (int part = 0; part < 3; ++part) {
        const std::string name = std::to_string(part);
        must(m.db->put("docs", {secret_row("secretid" + name), numbered_row("a" + name, 1), numbered_row("b" + name, 2)}));
        must(m.db->flush());
        m.remove("secretid" + name);
      }
      const uint64_t target = must(m.db->purge());
      const std::string before = contents(*m.db);
      uint64_t used = 0;
      for (const auto& [name, bytes] : m.disk()) used += bytes.size();
      m.fs.set_capacity(used + extra);
      int failures = 0;
      while (failures < 4 && !m.db->stats().read_only && m.db->stats().purged_seq < target) {
        const Status status = run_any_step(m);
        if (!status.ok()) ++failures;
        if (!status.ok() && !m.db->stats().read_only) CHECK_CODE(status, Code::kResourceExhausted);
        CHECK(contents(*m.db) == before);
      }
      if (m.db->stats().purged_seq >= target) check_gone(m.fs);
      m.fs.set_capacity(kWholeDisk);
      if (m.db->stats().read_only) {
        const std::string reason = m.db->stats().read_only_reason;
        CAPTURE(reason);
        CHECK((reason.find(".wal") != std::string::npos || reason.find("MANIFEST.tmp") != std::string::npos));
        ++ends["read-only"];
        m.power_cut();
        REQUIRE_OK(m.open());
        must(m.db->purge());
      } else {
        ++ends[failures == 0 ? "worked" : "full"];
      }
      run_purge(m, target);
      check_gone(m.fs);
      CHECK(contents(*m.db) == before);
      REQUIRE_OK(m.open());
      CHECK(contents(*m.db) == before);
      History::check_files(m);
    }
  }
  for (const auto& [end, count] : ends) MESSAGE(end << ": " << count);
  CHECK(ends["full"] > 20);
  CHECK(ends["worked"] > 20);
}

TEST_CASE("a failed read of a merge or purge changes nothing, and the next try works") {
  uint64_t reads = 0;
  int failed = 0;
  for (uint64_t n = 0; n <= reads; ++n) {  // the run with 0 has no fault, and counts the reads
    CAPTURE(n);
    DocsMachine m;
    for (int part = 0; part < 2; ++part) {
      const std::string name = std::to_string(part);
      must(m.db->put("docs", {secret_row("secretid" + name), numbered_row("a" + name, 1)}));
      must(m.db->flush());
      m.remove("secretid" + name);
    }
    const uint64_t target = must(m.db->purge());
    const std::string before = contents(*m.db);
    const uint64_t first = m.fs.reads();
    if (n > 0) m.fs.fail_read_at(first + n);
    for (int i = 0; m.db->stats().purged_seq < target; ++i) {
      REQUIRE(i < 50);
      const Status status = run_any_step(m);
      if (!status.ok()) {
        ++failed;
        CHECK_CODE(status, Code::kIoError);
      }
      CHECK_FALSE(m.db->stats().read_only);  // contents() reads too, so it must wait for the end
    }
    if (n == 0) reads = m.fs.reads() - first;
    CHECK(contents(*m.db) == before);
    check_gone(m.fs);
    REQUIRE_OK(m.open());
    CHECK(contents(*m.db) == before);
  }
  CHECK(failed > 10);
}
