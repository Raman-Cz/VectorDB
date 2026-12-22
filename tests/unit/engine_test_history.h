// Runs a list of actions on a simulated machine, stops it at any operation of the disk, and
// compares what the next open finds with a run that nothing has disturbed.
#pragma once

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "engine_test_machine.h"
#include "store/container.h"
#include "store/manifest.h"
#include "wal/wal.h"

namespace vw::test {

struct Action {
  std::string name;
  std::function<Status(Machine&)> run;
};

// What a caller knows, and what can exist.
struct Known {
  uint64_t safe = 0;       // the highest seq that was confirmed as `disk`
  uint64_t written = 0;    // the highest seq that was confirmed at all
  uint64_t possible = 0;   // one more than `written` if a request ended with kOutcomeUnknown
  uint64_t epoch = 0;
  uint64_t purged = 0;     // the highest purged_seq that somebody has seen
  std::string failed_action;  // empty: all of them worked
  Status failure;
};

class History {
 public:
  History(std::vector<Action> actions, const Options& options) : actions_(std::move(actions)), options_(options) {
    Machine m(kSeed, options_);
    const Known known = play(m, true);
    INFO(known.failed_action << ": " << known.failure.to_string());
    REQUIRE(known.failed_action.empty());
    operations_ = m.fs.operations();
  }

  uint64_t operations() const { return operations_; }
  const Options& options() const { return options_; }
  static constexpr uint64_t kSeed = 7;

  // Opens the database and runs the actions until one of them fails.
  Known play(Machine& m, bool record = false) {
    Known known;
    known.failure = m.open();
    if (!known.failure.ok()) {
      known.failed_action = "open";
      return known;
    }
    look(m, known, record);
    for (const Action& action : actions_) {
      known.failure = action.run(m);
      if (!known.failure.ok()) {
        known.failed_action = action.name;
        if (known.failure.code() == Code::kOutcomeUnknown) ++known.possible;
        return known;
      }
      look(m, known, record);
    }
    return known;
  }

  // The recovered state is the one after request `seq`, for a seq that the callers can accept.
  void check(Machine& m, const Known& known, uint64_t least) const {
    const Stats stats = m.db->stats();
    INFO("failed action: " << known.failed_action << ", recovered seq " << stats.seq);
    CHECK(stats.seq >= least);
    CHECK(stats.seq <= known.possible);
    REQUIRE(states_.contains(stats.seq));
    CHECK(contents(*m.db) == states_.at(stats.seq));
    CHECK(stats.epoch > known.epoch);
    CHECK_FALSE(stats.read_only);
    CHECK(stats.durable_seq == stats.seq);
    CHECK(stats.flushed_seq == stats.seq);
    CHECK(stats.purged_seq >= known.purged);
    check_files(m);
  }

  // The folder holds what the manifest names, and nothing else.
  static void check_files(Machine& m) {
    const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
    std::vector<std::string> expected = {"LOCK", "MANIFEST", wal::log_name(manifest.oldest_log)};
    for (const store::SegmentEntry& entry : manifest.segments) {
      expected.push_back(store::file_name(store::FileKind::kSegment, entry.number));
      for (const auto& [field, number] : entry.graphs) expected.push_back(store::file_name(store::FileKind::kGraph, number));
    }
    std::ranges::sort(expected);
    CHECK(m.files() == expected);
  }

 private:
  void look(Machine& m, Known& known, bool record) {
    const Stats stats = m.db->stats();
    known.safe = stats.durable_seq;
    known.written = known.possible = stats.seq;
    known.epoch = stats.epoch;
    CHECK(stats.purged_seq >= known.purged);
    known.purged = stats.purged_seq;
    if (!record) return;
    const auto [state, is_new] = states_.emplace(stats.seq, contents(*m.db));
    CHECK(state->second == contents(*m.db));  // background work changes nothing that a user sees
  }

  std::vector<Action> actions_;
  Options options_;
  std::map<uint64_t, std::string> states_;  // by seq
  uint64_t operations_ = 0;
};

// --- Actions ---

inline Action put_action(const std::string& id, int n, Durability level = Durability::kDisk, const std::string& collection = "docs") {
  return {"put " + id, [=](Machine& m) { return m.db->put(collection, {numbered_row(id, n)}, level).status(); }};
}
inline Action set_action(const std::string& id, int n, Durability level = Durability::kDisk) {
  return {"set " + id, [=](Machine& m) { return m.db->set("docs", {{id, {}, {}, {{"n", value(n)}, {"free", value(n)}}}}, level).status(); }};
}
inline Action remove_action(const std::string& id, Durability level = Durability::kDisk) {
  return {"remove " + id, [=](Machine& m) { return m.db->remove("docs", {id}, level).status(); }};
}
inline Action remove_where_action(int n) {
  return {"remove where", [=](Machine& m) { return m.db->remove_where("docs", equals("n", value(n))).status(); }};
}
inline Action create_action(const std::string& name = "docs") {
  return {"create " + name, [=](Machine& m) { return m.db->create_collection(docs_spec(name)).status(); }};
}
inline Action drop_action(const std::string& name = "docs") {
  return {"drop " + name, [=](Machine& m) { return m.db->drop_collection(name).status(); }};
}
inline Action change_action(const std::string& name, const SchemaChange& change) {
  return {name, [=](Machine& m) { return m.db->change_schema("docs", change).status(); }};
}
inline Action step_action(const std::string& name, Step step) {
  return {name, [=](Machine& m) { return m.db->run_step(step); }};
}
inline Action flush_action() {
  return {"flush", [](Machine& m) { return m.db->flush().status(); }};
}
inline Action purge_action() {
  return {"purge", [](Machine& m) { return m.db->purge().status(); }};
}
inline Action reopen_action() {
  return {"close and open", [](Machine& m) {
            VW_TRY(m.db->close());
            return m.open();
          }};
}

// Every kind of request, with requests between the steps of each flush.
inline std::vector<Action> crossing_actions() {
  constexpr Durability kOs = Durability::kOs;
  const Action build = step_action("build", Step::kFlushBuild);
  const Action publish = step_action("publish", Step::kFlushPublish);
  SchemaChange add;
  add.add_vector = VectorFieldSpec{"w", 1, Metric::kL2, ""};
  SchemaChange drop;
  drop.drop_vector = "w";
  return {create_action(), put_action("a", 1), put_action("b", 2, kOs), build, remove_action("a", kOs), publish,
          build, put_action("b", 3, kOs), set_action("b", 4, kOs), publish, build,
          change_action("add w", add), publish, build, publish,
          put_action("c", 5), build, drop_action(), create_action(), publish, put_action("c", 6, kOs),
          create_action("other"), put_action("x", 1, kOs, "other"), build, change_action("add w", add),
          publish, build, remove_action("c", kOs), step_action("sync", Step::kLogSync), publish,
          change_action("drop w", drop), step_action("seal", Step::kSeal), reopen_action(),
          put_action("d", 7, kOs), flush_action(), drop_action("other"), flush_action(), put_action("d", 8, kOs)};
}

}  // namespace vw::test
