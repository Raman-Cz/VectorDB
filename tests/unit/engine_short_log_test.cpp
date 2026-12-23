// A log that lost its end after the run: an incomplete copy, or somebody has deleted the newest file.
#include <functional>

#include "engine_test_salvage.h"
#include "engine_test_secret.h"
#include "wal/remains.h"

using namespace vw;
using namespace vw::test;

namespace {

using Files = std::map<std::string, Bytes>;

void step(DocsMachine& m, Step wanted) {
  REQUIRE(possible(*m.db, wanted));
  REQUIRE_OK(m.db->run_step(wanted));
}
void pause(DocsMachine& m) {
  m.clock.advance(300);
  step(m, Step::kSeal);
}
void rows(DocsMachine& m, int from, int count) {
  for (int i = from; i < from + count; ++i) m.put("r" + std::to_string(i), i);
}

struct History {
  const char* name;
  std::function<void(DocsMachine&)> run;
};
const std::vector<History> kHistories = {
    {"nothing", [](DocsMachine&) {}},
    {"rows", [](DocsMachine& m) { rows(m, 0, 5); }},
    {"a pause in the middle and at the end", [](DocsMachine& m) { rows(m, 0, 3); pause(m); rows(m, 3, 3); pause(m); }},
    {"a flush at the end", [](DocsMachine& m) { rows(m, 0, 3); must(m.db->flush()); }},
    {"two live logs", [](DocsMachine& m) { rows(m, 0, 3); must(m.db->purge()); rows(m, 3, 3); }},
    {"the newer of two live logs is empty", [](DocsMachine& m) { rows(m, 0, 3); pause(m); must(m.db->purge()); }},
    {"a publish directly after a pause", [](DocsMachine& m) {
       rows(m, 0, 2);
       must(m.db->purge());  // the memtable is sealed now, and its flush waits
       rows(m, 2, 2);
       pause(m);
       step(m, Step::kFlushBuild);
       step(m, Step::kFlushPublish);
       rows(m, 4, 3);
     }},
};

// All files as they can be after the newest logs have lost something: each log is cut before each of
// its groups, has only zeros from there on, or is deleted, and all newer ones are deleted.
std::vector<std::pair<std::string, Files>> shorter(const Files& files) {
  Machine disk;
  REQUIRE_OK(disk.fs.create_folder("db"));
  REQUIRE_OK(must(disk.fs.create("db/MANIFEST"))->write_at(0, files.at("MANIFEST")));
  const store::Manifest manifest = must(store::read_manifest(disk.fs, "db"));
  std::vector<uint64_t> logs;
  for (const auto& [name, bytes] : files) {
    if (wal::log_number(name) >= std::max<uint64_t>(manifest.oldest_log, 1)) logs.push_back(wal::log_number(name));
  }
  std::vector<std::pair<std::string, Files>> out;
  Files left = files;
  for (auto log = logs.rbegin(); log != logs.rend(); ++log) {
    const std::string name = wal::log_name(*log);
    REQUIRE_OK(must(disk.fs.create("db/" + name))->write_at(0, files.at(name)));
    const auto found = must(wal::find_remains(*must(disk.fs.open_read("db/" + name)), *log, {manifest.database_id, manifest.secret}));
    for (auto group = found.groups.rbegin(); group != found.groups.rend(); ++group) {
      left[name].resize(group->at);
      out.emplace_back(name + " ends at " + std::to_string(group->at), left);
      Files zeros = left;
      zeros[name].resize(files.at(name).size());
      out.emplace_back(name + " has zeros from " + std::to_string(group->at) + " on", std::move(zeros));
    }
    left.erase(name);
    out.emplace_back("without " + name, left);
  }
  return out;
}

// Opens these files. An open that refuses must leave them as they are.
Status open_files(Machine& copy, const Files& files) {
  REQUIRE_OK(copy.fs.create_folder("db"));
  for (const auto& [name, bytes] : files) REQUIRE_OK(must(copy.fs.create("db/" + name))->write_at(0, bytes));
  Status opened = copy.open();
  Files after = copy.disk();
  after["LOCK"] = files.at("LOCK");
  if (!opened.ok()) CHECK(after == files);
  return opened;
}

}  // namespace

TEST_CASE("after a close, a log that lost its end or its file is damage, and nothing is changed") {
  for (const History& history : kHistories) {
    CAPTURE(history.name);
    DocsMachine m;
    history.run(m);
    const std::string before = contents(*m.db);
    REQUIRE_OK(m.db->close());
    m.db.reset();
    const Files files = m.disk();
    const auto cuts = shorter(files);
    CHECK(cuts.size() >= 2);  // the seal, and the file
    for (const auto& [cut, rest] : cuts) {
      CAPTURE(cut);
      Machine copy;
      CHECK_CODE(open_files(copy, rest), Code::kDamaged);
    }
    REQUIRE_OK(m.open());
    CHECK(m.db->stats().recovery.clean_end);
    CHECK(contents(*m.db) == before);
  }
}

TEST_CASE("after a kill, no open says that the end is clean, whatever is missing") {
  int opened = 0;
  for (const History& history : kHistories) {
    CAPTURE(history.name);
    DocsMachine m;
    history.run(m);
    m.process_kill();
    const Files files = m.disk();
    auto cuts = shorter(files);
    cuts.emplace_back("everything is there", files);
    for (const auto& [cut, rest] : cuts) {
      CAPTURE(cut);
      Machine copy;
      const Status status = open_files(copy, rest);
      if (!status.ok()) {
        CHECK_CODE(status, Code::kDamaged);  // the manifest or a newer log proves the lost group
        continue;
      }
      ++opened;
      CHECK_FALSE(copy.db->stats().recovery.clean_end);
    }
  }
  CHECK(opened > 20);
}

TEST_CASE("a new database, a backup and a salvaged folder have a clean end") {
  DocsMachine m;
  CHECK(m.db->stats().recovery.clean_end);
  rows(m, 0, 3);
  REQUIRE_OK(m.db->backup("copy"));
  REQUIRE_OK(m.db->close());
  must(salvage(m.env, "db", "new"));
  for (const char* folder : {"copy", "new"}) {
    CAPTURE(folder);
    CHECK(must(Database::open(m.env, folder, manual_options()))->stats().recovery.clean_end);
  }
}

TEST_CASE("a close that cannot note the end of the log says so, and every row is there") {
  const auto fill = [](DocsMachine& m) { rows(m, 0, 4); };
  uint64_t first = 0;
  uint64_t last = 0;
  {
    DocsMachine m;
    fill(m);
    first = m.fs.operations() + 1;
    REQUIRE_OK(m.db->close());
    last = m.fs.operations();
  }
  int refused = 0;
  for (uint64_t at = first; at <= last; ++at) {
    for (const bool crash : {false, true}) {
      CAPTURE(at);
      CAPTURE(crash);
      DocsMachine m;
      fill(m);
      const std::string before = contents(*m.db);
      crash ? m.fs.crash_at(at) : m.fs.fail_sync_at(at);
      const bool closed = m.db->close().ok();
      m.power_cut();
      REQUIRE_OK(m.open());
      CHECK(contents(*m.db) == before);
      if (closed) CHECK(m.db->stats().recovery.clean_end);
      if (!crash && !closed) ++refused;
    }
  }
  CHECK(refused >= 6);  // the seal and its sync; then the folder, the new manifest, its rename, the folder
  DocsMachine full;
  fill(full);
  const std::string before = contents(*full.db);
  full.fs.set_capacity(1);
  const Status answer = full.db->close();
  CHECK_FALSE(answer.ok());
  full.db.reset();
  full.fs.set_capacity(UINT64_MAX);
  REQUIRE_OK(full.open());
  CHECK(contents(*full.db) == before);
  CHECK_FALSE(full.db->stats().recovery.clean_end);
}
