// Old files can hold deleted rows. When the disk refuses to delete one, the engine tries again by
// itself, also when nobody writes any more (docs/DESIGN.md sections 8 and 12).
#include <algorithm>
#include <atomic>

#include "engine_test_bench.h"
#include "engine_test_secret.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

// Refuses to delete files with one ending, a number of times.
class RefusingFs : public Fs {
 public:
  explicit RefusingFs(SimFs& disk) : disk_(disk) {}
  void refuse(const std::string& ending, int times) {
    ending_ = ending;
    left_ = times;
  }
  int refused() const { return refused_; }

  Status remove(const std::string& path) override {
    if (left_ > 0 && path.ends_with(ending_)) {
      --left_;
      ++refused_;
      return {Code::kIoError, "the test refuses to delete " + path};
    }
    return disk_.remove(path);
  }
  Result<std::unique_ptr<File>> create(const std::string& path) override { return disk_.create(path); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override { return disk_.create_or_replace(path); }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override { return disk_.open_read(path); }
  Status rename(const std::string& from, const std::string& to) override { return disk_.rename(from, to); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return disk_.list(folder); }
  Status create_folder(const std::string& folder) override { return disk_.create_folder(folder); }
  Status remove_folder(const std::string& folder) override { return disk_.remove_folder(folder); }
  Status sync_folder(const std::string& folder) override { return disk_.sync_folder(folder); }
  Result<uint64_t> free_space(const std::string& folder) override { return disk_.free_space(folder); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    return disk_.lock(folder, note);
  }

 private:
  SimFs& disk_;
  std::string ending_;  // set before the threads of a database see it
  std::atomic<int> left_{0};
  std::atomic<int> refused_{0};
};

struct OldFiles {
  explicit OldFiles(const Options& options) : env{fs, options.manual ? static_cast<Clock&>(clock) : real_env().clock, random} {
    db = must(Database::open(env, "db", options));
    must(db->create_collection(docs_spec()));
  }
  // One flush, and with `ending` .seg or .graph also a graph and a rewrite of the segment.
  void make_old_file(const std::string& ending) {
    must(db->put("docs", {numbered_row("a", 1), numbered_row("b", 2), numbered_row("c", 3)}));
    if (ending == ".wal") fs.refuse(ending, 1);
    must(db->flush());
    if (ending == ".wal") return;
    REQUIRE(finish([&] { return db->stats().collections.at("docs").graphs == 1; }));
    fs.refuse(ending, 1);
    must(db->remove("docs", {"a"}));
    REQUIRE(finish([&] { return db->stats().collections.at("docs").deleted_rows == 0; }));
  }
  template <typename Question>
  bool finish(Question question) {
    if (clock_is_real) return becomes_true(question);
    for (int i = 0; i < 20 && !question(); ++i) {
      for (const Step step : {Step::kMergePublish, Step::kMergeBuild}) {
        if (possible(*db, step)) REQUIRE_OK(db->run_step(step));
      }
    }
    return question();
  }
  int count(const std::string& ending) {
    return static_cast<int>(std::ranges::count_if(must(disk.list("db")), [&](const std::string& name) { return name.ends_with(ending); }));
  }

  SimFs disk{1};
  RefusingFs fs{disk};
  SimClock clock;
  SimRandom random{1};
  bool clock_is_real = false;
  Env env;
  std::shared_ptr<Database> db;
};

Options with_small_graphs(Options options) {
  options.graph_min_rows = 3;  // two rows are left after the delete, so there is no second graph
  return options;
}

}  // namespace

TEST_CASE("an old file that the disk refuses to delete goes away later, without another write") {
  for (const std::string ending : {".seg", ".graph", ".wal"}) {
    for (const bool by_merge : {false, true}) {
      CAPTURE(ending);
      CAPTURE(by_merge);
      OldFiles m(with_small_graphs(manual_options()));
      m.make_old_file(ending);
      const int left = ending == ".graph" ? 0 : 1;  // the files that the database still uses
      REQUIRE(m.fs.refused() == 1);
      CHECK(m.count(ending) == left + 1);
      CHECK(m.db->stats().old_files == 1);
      CHECK_FALSE(possible(*m.db, Step::kMergePublish));  // it waits, as after every error
      if (by_merge) {
        REQUIRE_OK(m.db->merge());
      } else {
        m.clock.advance(kRetryAfterMs);
      }
      REQUIRE(possible(*m.db, Step::kMergePublish));
      REQUIRE_OK(m.db->run_step(Step::kMergePublish));
      CHECK(m.count(ending) == left);
      CHECK(m.db->stats().old_files == 0);
      CHECK_FALSE(possible(*m.db, Step::kMergePublish));
      m.disk.power_cut();  // the folder was synced, so the name does not come back
      CHECK(m.count(ending) == left);
      m.db.reset();
    }
  }
}

TEST_CASE("with threads, a refused old file goes away by itself") {
  for (const std::string ending : {".seg", ".graph", ".wal"}) {
    CAPTURE(ending);
    OldFiles m(with_small_graphs(threaded(64 << 20)));
    m.clock_is_real = true;
    m.make_old_file(ending);
    CHECK(becomes_true([&] { return m.fs.refused() == 1; }));
    CHECK(becomes_true([&] { return m.db->stats().old_files == 0; }));
    CHECK(m.count(ending) == (ending == ".graph" ? 0 : 1));
  }
}

TEST_CASE("the wait after each refused delete is longer, up to one minute") {
  OldFiles m(manual_options());
  m.fs.refuse(".wal", 1000);
  must(m.db->put("docs", {numbered_row("a", 1)}));
  must(m.db->flush());
  for (const uint64_t seconds : {1U, 2U, 4U, 8U, 16U, 32U, 60U, 60U}) {
    CAPTURE(seconds);
    m.clock.advance(seconds * 1000 - 1);
    CHECK_FALSE(possible(*m.db, Step::kMergePublish));
    m.clock.advance(1);
    REQUIRE(possible(*m.db, Step::kMergePublish));
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    CHECK(m.db->stats().old_files == 1);
  }
  CHECK_FALSE(m.db->stats().read_only);
  REQUIRE_OK(m.db->merge());  // it ends the wait, and the waits begin again with one second
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  m.clock.advance(kRetryAfterMs);
  CHECK(possible(*m.db, Step::kMergePublish));
}

TEST_CASE("a file that a reader holds is no work until the reader ends") {
  Bench bench;
  must(bench.commit(bench.put("a", 1)));
  {
    const auto hold = must(bench.committer().hold_files());
    bench.flush();
    CHECK(bench.shared.unused.size() == 1);  // the log
    bench.clock.advance(kRetryAfterMs);
    CHECK_FALSE(bench.committer().can_delete_files());
    REQUIRE_OK(bench.committer().run_timers());
    CHECK(bench.shared.unused.size() == 1);
    bench.clock.advance(kRetryAfterMs);
  }
  CHECK(bench.committer().can_delete_files());
  REQUIRE_OK(bench.committer().run_timers());
  CHECK(bench.shared.unused.empty());
}
