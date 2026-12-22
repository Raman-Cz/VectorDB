// Files on hold for a backup: they form one consistent set, and nobody deletes them.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "engine/file_hold.h"
#include "engine/flush.h"
#include "engine/jobs.h"
#include "engine/recovery.h"
#include "engine_test_bench.h"
#include "store/manifest.h"
#include "wal/wal.h"

namespace vw::test {
namespace {

using Hold = std::shared_ptr<const FileHold>;

void copy_file(Fs& fs, const std::string& name, uint64_t bytes, const std::string& to) {
  const auto in = must(fs.open_read(join_path("db", name)));
  Bytes content(bytes == 0 ? must(in->size()) : bytes);
  REQUIRE_OK(read_exact(*in, 0, content));
  const auto out = must(fs.create(join_path(to, name)));
  REQUIRE_OK(out->write_at(0, content));
  REQUIRE_OK(out->sync(SyncKind::kFull));
}

// A copy as a backup makes it, opened like any database.
std::shared_ptr<Database> open_copy(Env& env, const FileHold& hold, const std::string& to) {
  REQUIRE_OK(env.fs.create_folder(to));
  for (const std::string& name : hold.data_files()) copy_file(env.fs, name, 0, to);
  for (const LogPart& log : hold.logs()) copy_file(env.fs, wal::log_name(log.number), log.bytes, to);
  REQUIRE_OK(store::publish_manifest(env.fs, to, hold.manifest()));
  return must(Database::open(env, to, manual_options()));
}

void seal(Bench& bench) { REQUIRE_OK(bench.committer().seal_memtable()); }
void flush(Bench& bench) {
  if (bench.committer().oldest_sealed() == nullptr) seal(bench);
  FlushResult built = must(build_flush(bench.shared, bench.committer().oldest_sealed()));
  REQUIRE_OK(bench.committer().publish_flush(built));
}

std::vector<std::string> names_of(const FileHold& hold) {
  std::vector<std::string> names = hold.data_files();
  for (const LogPart& log : hold.logs()) names.push_back(wal::log_name(log.number));
  return names;
}
int missing(Bench& bench, const std::vector<std::string>& names) {
  const std::vector<std::string> there = must(bench.fs.list("db"));
  return static_cast<int>(std::ranges::count_if(names, [&](const std::string& name) { return std::ranges::find(there, name) == there.end(); }));
}

// The manifest holds the mark of a:1, and a:2 is only in the log.
void cross_a_mark(Bench& bench) {
  must(bench.commit(bench.put("a", 1)));
  flush(bench);
  must(bench.commit(bench.put("c", 1)));
  seal(bench);
  must(bench.commit(bench.put("a", 2), Durability::kOs));
  flush(bench);
  must(bench.commit(bench.put("b", 1), Durability::kOs));
}

}  // namespace

TEST_CASE("files on hold give the database of that moment, whatever happens later") {
  Bench bench;
  cross_a_mark(bench);
  const Hold hold = must(bench.committer().hold_files());
  CHECK(hold->seq() == bench.view()->snapshot.seq);
  CHECK(hold->logs().size() == 1);
  CHECK(hold->data_files().size() == 2);

  must(bench.commit(bench.put("a", 3)));
  must(bench.commit(bench.remove({"b"})));
  seal(bench);  // the log on hold is complete now, and longer than the held part
  must(bench.commit(DropCall{"docs"}));
  seal(bench);
  flush(bench);
  flush(bench);
  CHECK(missing(bench, names_of(*hold)) == 0);

  const auto copy = open_copy(bench.env, *hold, "copy");
  CHECK(copy->stats().seq == hold->seq());
  const GetResult rows = must(copy->get("docs", {"a", "b", "c"}, kAll));
  REQUIRE(rows.rows.size() == 3);
  CHECK(describe(rows.rows[0]) == describe(numbered_row("a", 2)));
  CHECK(describe(rows.rows[1]) == describe(numbered_row("b", 1)));
}

TEST_CASE("a hold covers every live log, each with its length") {
  Bench bench;
  must(bench.commit(bench.put("a", 1)));
  seal(bench);
  must(bench.commit(bench.put("b", 2)));
  seal(bench);
  must(bench.commit(bench.put("c", 3), Durability::kOs));
  const Hold hold = must(bench.committer().hold_files());
  REQUIRE(hold->logs().size() == 3);
  for (size_t i = 0; i < 2; ++i) {
    const std::string path = join_path("db", wal::log_name(hold->logs()[i].number));
    CHECK(hold->logs()[i].bytes == bench.fs.content(path)->size());
  }
  const auto copy = open_copy(bench.env, *hold, "copy");
  CHECK(copy->stats().collections.at("docs").rows == 3);
}

TEST_CASE("everything on hold is safe from a power cut") {
  Bench bench;
  cross_a_mark(bench);
  const Hold hold = must(bench.committer().hold_files());
  const std::string log = join_path("db", wal::log_name(hold->logs().back().number));
  const Bytes before = bench.fs.content(log).value();
  REQUIRE(before.size() >= hold->logs().back().bytes);
  bench.fs.power_cut();
  const Bytes after = bench.fs.content(log).value();
  REQUIRE(after.size() >= hold->logs().back().bytes);
  CHECK(std::equal(before.begin(), before.begin() + static_cast<std::ptrdiff_t>(hold->logs().back().bytes), after.begin()));
}

TEST_CASE("the last of two holds gives the files free, and the timer deletes them") {
  Bench bench;
  must(bench.commit(bench.put("a", 1)));
  flush(bench);
  Hold first = must(bench.committer().hold_files());
  Hold second = must(bench.committer().hold_files());
  const std::vector<std::string> names = names_of(*first);
  must(bench.commit(DropCall{"docs"}));
  flush(bench);
  const auto wait_and_run = [&] {
    bench.clock.advance(kRetryAfterMs);
    REQUIRE_OK(bench.committer().run_timers());
  };
  first.reset();
  const uint64_t syncs = bench.syncs();
  wait_and_run();
  CHECK(missing(bench, names) == 0);
  CHECK(bench.syncs() == syncs);  // a look at files on hold costs no sync
  CHECK(bench.committer().ms_until_timer() == kRetryAfterMs);
  second.reset();
  CHECK(missing(bench, names) == 0);  // the end of a hold itself deletes nothing
  wait_and_run();
  CHECK(missing(bench, names) == static_cast<int>(names.size()));
}

TEST_CASE("a hold needs a log that can still be synced") {
  Bench bench;
  must(bench.commit(bench.put("a", 1), Durability::kOs));
  bench.fs.fail_sync_at(bench.fs.operations() + 1);
  CHECK(bench.committer().hold_files().status().code() == Code::kIoError);
  CHECK(bench.shared.health.read_only());
  CHECK(bench.committer().hold_files().status().code() == Code::kReadOnly);
}

TEST_CASE("a hold may end after the database") {
  Hold hold;
  {
    Bench bench;
    must(bench.commit(bench.put("a", 1)));
    hold = must(bench.committer().hold_files());
  }
  CHECK(hold->manifest().schemas.empty());  // no flush yet: the collection is in the log
  hold.reset();
}

TEST_CASE("holds during writes and flushes are all consistent" * doctest::timeout(120)) {
  SimFs fs(3);
  SimClock clock;
  SimRandom random{3};
  Env env{fs, clock, random};
  Options options = manual_options();
  options.manual = false;
  options.flush_bytes = 20'000;
  Shared shared(env, "db", options);
  Opened opened = must(open_folder(shared));
  Jobs jobs(shared, std::move(opened.committer));
  must(jobs.write(CreateCall{docs_spec()}, Durability::kDisk));
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    const auto schema = jobs.view().get()->snapshot.collections.at("docs")->schema;
    for (int n = 0; !stop; ++n) {
      // Both rows change in one request, so a consistent copy never shows two different numbers.
      Call call = must(make_put(*schema, {numbered_row("a", n), numbered_row("b", n), numbered_row("n" + std::to_string(n), n)}));
      must(jobs.write(std::move(call), Durability::kOs));
    }
  });
  for (int i = 0; i < 12; ++i) {
    const uint64_t flushed = jobs.view().flushed_seq;
    const Hold hold = must(jobs.hold_files());
    for (int turn = 0; jobs.view().flushed_seq == flushed && turn < 2'000; ++turn) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto copy = open_copy(env, *hold, "copy" + std::to_string(i));
    CHECK(copy->stats().seq == hold->seq());
    const GetResult rows = must(copy->get("docs", {"a", "b"}, kAll));
    if (hold->seq() < 2) continue;
    REQUIRE(rows.rows.size() == 2);
    CHECK(std::get<int64_t>(rows.rows[0].metadata.at("n").data) == std::get<int64_t>(rows.rows[1].metadata.at("n").data));
    CHECK(copy->stats().collections.at("docs").rows == hold->seq() - 1 + 2);
  }
  stop = true;
  writer.join();
  REQUIRE_OK(jobs.stop());
  CHECK(jobs.hold_files().status().code() == Code::kInvalidArgument);
}

}  // namespace vw::test
