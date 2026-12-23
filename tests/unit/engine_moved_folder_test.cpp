// Somebody moves the folder of an open database, and perhaps puts another database in its place.
// Files that are open stay ours, but every name leads to the files of somebody else then.
// Design: docs/DESIGN.md section 6.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "engine_test_gate.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

using Work = std::function<Status(Database&)>;

Status run_steps(Database& db) {
  for (int i = 0; i < 50; ++i) {
    const std::vector<Step> steps = db.possible_steps();
    const auto next = std::ranges::find_if(steps, [](Step step) { return step != Step::kLogSync && step != Step::kSeal; });
    if (next == steps.end()) return {};
    VW_TRY(db.run_step(*next));
  }
  return {};
}

const std::vector<std::pair<std::string, Work>>& all_work() {
  static const std::vector<std::pair<std::string, Work>> work = {
      {"flush", [](Database& db) { return db.flush().status(); }},
      {"merge and graph", [](Database& db) { return db.merge().ok() ? run_steps(db) : Status(); }},
      {"purge", [](Database& db) { return db.purge().ok() ? run_steps(db) : Status(); }},
  };
  return work;
}

// The changes of names in the folder since then. A write to an open file is none: it goes into the
// folder that was moved.
std::vector<std::string> name_changes_since(const SimFs& disk, uint64_t from) {
  std::vector<std::string> out;
  const std::vector<std::string> trace = disk.trace();
  for (size_t i = from; i < trace.size(); ++i) {
    const std::string line = trace[i].substr(trace[i].find(' ') + 1);
    if (!line.starts_with("write ") && !(line.starts_with("sync ") && !line.starts_with("sync folder"))) out.push_back(line);
  }
  return out;
}

void prepare(GateMachine& m) {
  for (int i = 0; i < 12; ++i) must(m.db->put("docs", {numbered_row("a" + std::to_string(i), i)}));
  REQUIRE_OK(m.db->flush().status());
  must(m.db->put("docs", {numbered_row("a1", 100), numbered_row("b", 101)}));
  must(m.db->remove("docs", {"a2"}));
}

}  // namespace

TEST_CASE("after an exchange of the folder at any moment, the engine changes no name and says why") {
  Options options = manual_options();
  options.graph_min_rows = 8;
  for (const auto& [name, work] : all_work()) {
    CAPTURE(name);
    bool reached = true;
    int noticed = 0;
    for (int number = 1; reached; ++number) {
      CAPTURE(number);
      GateMachine m(options);
      prepare(m);
      reached = false;
      int calls = 0;
      uint64_t since = 0;
      // The new LOCK file stands for the whole new folder. The exchange happens directly before the
      // disk gets this call, so a name change in this call itself is the gap that stays.
      m.fs.set([&](const std::string&, const std::string&) {
        if (++calls != number) return Status();
        REQUIRE_OK(m.disk.remove("db/LOCK"));
        REQUIRE_OK(m.disk.create("db/LOCK").status());
        reached = true;
        since = m.disk.operations() + 1;
        return Status();
      });
      static_cast<void>(work(*m.db));
      if (!reached) break;
      const auto put = m.db->put("docs", {numbered_row("late", 1)});
      CHECK_CODE(put.status(), Code::kReadOnly);
      CHECK(put.status().message().find("db/LOCK") != std::string::npos);
      for (const auto& [other, again] : all_work()) static_cast<void>(again(*m.db));
      CHECK_CODE(m.db->close(), Code::kReadOnly);
      CHECK(name_changes_since(m.disk, since) == std::vector<std::string>{});
      ++noticed;
    }
    CHECK(noticed > 5);
  }
}

namespace {

std::map<std::string, std::filesystem::file_time_type> files_in(const std::string& folder) {
  std::map<std::string, std::filesystem::file_time_type> out;
  for (const auto& file : std::filesystem::directory_iterator(folder)) out[file.path().filename().string()] = file.last_write_time();
  return out;
}

void fill(const std::string& folder, const std::string& prefix, const Options& options) {
  auto db = must(Database::open(real_env(), folder, options));
  must(db->create_collection(docs_spec()));
  for (int i = 0; i < 10; ++i) must(db->put("docs", {numbered_row(prefix + std::to_string(i), i)}));
  must(db->flush());
  must(db->remove("docs", {prefix + "3"}));
  REQUIRE_OK(db->close());
}

std::string contents_of(const std::string& folder, const Options& options) {
  auto db = must(Database::open(real_env(), folder, options));
  REQUIRE_OK(db->check());
  std::string out = contents(*db);
  REQUIRE_OK(db->close());
  return out;
}

}  // namespace

TEST_CASE("real disk: a restored copy in the place of an open database stays whole, and so does the old one") {
  const TempFolder temp;
  const std::string here = temp.path() + "/db";
  const std::string old = temp.path() + "/old";
  const std::string copy = temp.path() + "/copy";
  for (const bool manual : {true, false}) {
    for (const bool only_close : {true, false}) {
      CAPTURE(manual);
      CAPTURE(only_close);
      Options options = manual_options();
      options.manual = manual;
      options.graph_min_rows = 5;
      fill(here, "ours", options);
      fill(copy, "restored", options);
      const std::string restored = contents_of(copy, options);

      auto db = must(Database::open(real_env(), here, options));
      const std::string full_path = must(real_env().fs.full_path(here));  // messages have no links in it
      must(db->put("docs", {numbered_row("ours4", 400), numbered_row("ours11", 11)}));
      const std::string ours = contents(*db);
      std::filesystem::rename(here, old);
      std::filesystem::rename(copy, here);
      const auto files = files_in(here);
      if (!only_close) {
        for (const auto& [name, work] : all_work()) {
          CAPTURE(name);
          const Status done = work(*db);
          CHECK((name != "flush" || !done.ok()));
        }
        const Status put = db->put("docs", {numbered_row("late", 1)}).status();
        CHECK_CODE(put, Code::kReadOnly);
        // A worker can ask between the two renames. Then there is no folder at all.
        const auto says_why = [&](const Status& status) {
          const bool moved = status.message().find("the folder " + full_path + " was moved or deleted") != std::string::npos;
          return status.message().find("another folder is now at " + full_path) != std::string::npos || (!manual && moved);
        };
        CHECK_MESSAGE(says_why(put), put.message());
        // Reads go on, but a text of a segment comes from the file, and its name leads to the copy now.
        CHECK(must(db->get("docs", {"ours1"}, {.vectors = true, .metadata = true})).rows.size() == 1);
        CHECK(must(db->get("docs", {"restored1"}, {})).rows.empty());
        const Status text = db->get("docs", {"ours1"}, kAll).status();
        CHECK_CODE(text, Code::kIoError);
        CHECK_MESSAGE(says_why(text), text.message());
      }
      const Status closed = db->close();
      if (!only_close) CHECK_CODE(closed, Code::kReadOnly);
      if (only_close && manual) REQUIRE_OK(closed);  // with threads, a graph build can have asked before
      db.reset();
      CHECK(files_in(here) == files);
      CHECK(contents_of(here, options) == restored);
      CHECK(contents_of(old, options) == ours);
      std::filesystem::remove_all(here);
      std::filesystem::remove_all(old);
    }
  }
}

TEST_CASE("a close can come in the middle of a read that asks about the folder") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  Options options = manual_options();
  options.manual = false;
  for (int round = 0; round < 10; ++round) {
    fill(folder, "row", options);
    auto db = must(Database::open(real_env(), folder, options));
    std::atomic<int> reads{0};
    std::atomic<int> wrong{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
      readers.emplace_back([&] {
        for (;;) {
          const auto got = db->get("docs", {"row1", "row2"}, kAll);
          if (got.status().code() == Code::kInvalidArgument) return;  // the database is closed
          if (!got.ok() || got->rows.size() != 2) ++wrong;
          ++reads;
        }
      });
    }
    while (reads < 100) std::this_thread::yield();
    CHECK(db->close().ok());
    for (std::thread& reader : readers) reader.join();
    CHECK(wrong == 0);
    db.reset();
    std::filesystem::remove_all(folder);
  }
}

TEST_CASE("real disk: one question about the folder costs a few microseconds") {
  const TempFolder temp;
  const auto lock = must(real_env().fs.lock(temp.path(), "me"));
  constexpr int kQuestions = 20'000;
  const auto begin = std::chrono::steady_clock::now();
  int good = 0;
  for (int i = 0; i < kQuestions; ++i) good += lock->still_here().ok() ? 1 : 0;
  const auto end = std::chrono::steady_clock::now();
  CHECK(good == kQuestions);
  MESSAGE("one question: " << std::chrono::duration<double, std::micro>(end - begin).count() / kQuestions << " us");
}
