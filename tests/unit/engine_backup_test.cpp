// Database::backup(): the copy is the state at one seq, and it is safe. A fault never harms the
// source, and what is left in the target is no database.
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>

#include "base/plant.h"
#include "build_kind.h"
#include "engine_test_full.h"
#include "engine_test_history.h"
#include "wal/remains.h"

namespace vw::test {
namespace {

const std::string kTarget = "copy";

Result<std::shared_ptr<Database>> open_target(Machine& m, const std::string& folder = kTarget) {
  return Database::open(m.env, folder, manual_options());
}

bool has_files(Machine& m, const std::string& folder = kTarget) {
  const auto names = m.fs.list(folder);
  return names.ok() && std::ranges::any_of(names.value(), [](const std::string& name) { return name != "LOCK"; });
}

// After a backup that did not end well: nothing is there, or no open accepts it, or it is complete.
// Returns true if it is complete.
bool target_is_whole(Machine& m, const std::string& expected) {
  if (!has_files(m)) return false;
  const auto copy = open_target(m);
  if (!copy.ok()) {
    CHECK_CODE(copy.status(), Code::kDamaged);
    CHECK_FALSE(m.fs.content(kTarget + "/MANIFEST").has_value());  // it comes last, when all files are safe
    return false;
  }
  CHECK(contents(*copy.value()) == expected);
  CHECK(copy.value()->stats().seq == m.db->stats().seq);
  REQUIRE_OK(copy.value()->check());
  return true;
}

}  // namespace

TEST_CASE("a backup is the same database, and the source does not change") {
  FullMachine m;
  m.put("fast", 9, Durability::kOs);
  const std::string before = contents(*m.db);
  const uint64_t seq = m.db->stats().seq;
  REQUIRE_OK(m.db->check());  // it syncs the log
  const auto disk = m.disk();
  REQUIRE_OK(m.db->backup(kTarget + "/"));
  CHECK(m.disk() == disk);
  CHECK(contents(*m.db) == before);
  must(m.db->flush());
  m.put("later", 1);

  m.fs.power_cut();  // the copy is safe at once
  REQUIRE_OK(m.open());
  const auto copy = must(open_target(m));
  CHECK(copy->stats().seq == seq);
  CHECK(contents(*copy) == before);
  CHECK(copy->stats().collections.at("docs").graphs == 1);
  CHECK(copy->stats().recovery.clean_end);  // the copy proves its whole log, as after a close
  // It is alive, and it has no connection with the source.
  must(copy->put("docs", {numbered_row("only here", 1)}));
  CHECK(m.number_of("only here") == -1);
  REQUIRE_OK(copy->backup("copy of the copy"));
}

TEST_CASE("an open of the copy notices if the last request is missing at the end of its log") {
  FullMachine m;
  m.put("last", 9, Durability::kOs);
  REQUIRE_OK(m.db->backup(kTarget));
  const store::Manifest manifest = must(store::read_manifest(m.fs, kTarget));
  const auto names = must(m.fs.list(kTarget));
  uint64_t newest = 0;
  for (const std::string& name : names) newest = std::max(newest, wal::log_number(name));
  const std::string path = kTarget + "/" + wal::log_name(newest);
  const auto groups = must(wal::find_remains(*must(m.fs.open_read(path)), newest, {manifest.database_id, manifest.secret})).groups;
  REQUIRE_FALSE(groups.empty());
  m.fs.overwrite(path, groups.back().at, Bytes(m.fs.content(path)->size() - groups.back().at));  // as if the file were cut
  CHECK_CODE(open_target(m).status(), Code::kDamaged);
}

TEST_CASE("a backup takes only a new or empty folder outside of the database") {
  DocsMachine m;
  m.put("a", 1);
  CHECK_CODE(m.db->backup(""), Code::kInvalidArgument);
  CHECK_CODE(m.db->backup("db"), Code::kInvalidArgument);
  CHECK_CODE(m.db->backup("db//"), Code::kInvalidArgument);
  CHECK_CODE(m.db->backup("db/inside"), Code::kInvalidArgument);
  CHECK_CODE(m.db->backup("no/such/folder"), Code::kNotFound);
  REQUIRE_OK(m.db->backup("db2"));  // only the start of the name is equal
  const Bytes manifest = *m.fs.content("db2/MANIFEST");
  CHECK_CODE(m.db->backup("db2"), Code::kAlreadyExists);
  CHECK(m.fs.content("db2/MANIFEST") == manifest);

  REQUIRE_OK(m.fs.create_folder("notes"));
  REQUIRE_OK(must(m.fs.create("notes/todo.txt"))->write_at(0, bytes_of("x")));
  CHECK_CODE(m.db->backup("notes"), Code::kAlreadyExists);
  CHECK(must(m.fs.list("notes")) == std::vector<std::string>{"todo.txt"});

  REQUIRE_OK(m.fs.create_folder("empty"));
  REQUIRE_OK(m.db->backup("empty"));
  // A backup that was stopped at its start leaves only LOCK.
  REQUIRE_OK(m.fs.create_folder("stopped"));
  must(m.fs.lock("stopped", "x")).reset();
  REQUIRE_OK(m.db->backup("stopped"));
  // Another call fills this folder now.
  REQUIRE_OK(m.fs.create_folder("busy"));
  const auto lock = must(m.fs.lock("busy", "x"));
  CHECK_CODE(m.db->backup("busy"), Code::kLocked);
  REQUIRE_OK(m.db->close());
  CHECK_CODE(m.db->backup("closed"), Code::kInvalidArgument);
}

TEST_CASE("a backup refuses a folder that other users can write to, on the real disk") {
  const TempFolder folder;
  const auto db = must(Database::open(real_env(), join_path(folder.path(), "db"), manual_options()));
  must(db->create_collection(docs_spec()));
  must(db->put("docs", {numbered_row("a", 1)}));
  const std::string target = join_path(folder.path(), "shared");
  REQUIRE_OK(real_env().fs.create_folder(target));
  for (const mode_t mode : {mode_t{0777}, mode_t{0720}, mode_t{0702}}) {
    CAPTURE(mode);
    REQUIRE(::chmod(target.c_str(), mode) == 0);
    const auto changed = std::filesystem::last_write_time(target);
    CHECK_CODE(db->backup(target), Code::kInvalidArgument);
    CHECK(must(real_env().fs.list(target)).empty());
    // No file was there for a moment either: the open of the copy also refuses the folder, but then
    // the other user could already read everything.
    CHECK(std::filesystem::last_write_time(target) == changed);
    struct stat info {};
    REQUIRE(::stat(target.c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == mode);
  }
  REQUIRE(::chmod(target.c_str(), 0700) == 0);
  REQUIRE_OK(db->backup(target));
  const auto copy = must(Database::open(real_env(), target, manual_options()));
  CHECK(contents(*copy) == contents(*db));
}

TEST_CASE("a backup of a damaged file fails, and the source stays as it is") {
  DocsMachine m;
  must(m.db->put("docs", {{"long", {}, {{"body", std::string(300'000, 'x')}}, {}}}));
  must(m.db->flush());
  REQUIRE(m.fs.flip_bit("db/" + m.files_like(".seg").at(0), 150'000 * 8));
  const Status status = m.db->backup(kTarget);
  CHECK_CODE(status, Code::kDamaged);
  CHECK(status.message().find("deleted. Try again") != std::string::npos);
  CHECK_CODE(m.fs.list(kTarget).status(), Code::kNotFound);
  CHECK_FALSE(m.db->stats().read_only);
  m.put("a", 1);
}

TEST_CASE("a backup leaves the space free that the database keeps for itself") {
  Options options = manual_options();
  options.min_free_disk = 400'000;
  DocsMachine m(1, options);
  must(m.db->put("docs", {{"long", {}, {{"body", std::string(200'000, 'x')}}, {}}}));
  must(m.db->flush());
  const uint64_t needed = 260'000;
  const uint64_t used = uint64_t{1} << 30;
  m.fs.set_capacity(used);
  const uint64_t taken = used - must(m.fs.free_space("db"));
  m.fs.set_capacity(taken + 400'000 + needed / 2);
  const Status status = m.db->backup(kTarget);
  CHECK_CODE(status, Code::kResourceExhausted);
  CHECK_CODE(m.fs.list(kTarget).status(), Code::kNotFound);
  m.put("a", 1);  // the source still has its space
  m.fs.set_capacity(taken + 400'000 + needed * 4);
  REQUIRE_OK(m.db->backup(kTarget));
}

TEST_CASE("a crash at any operation of a backup: the source has everything, the target is whole or no database") {
  uint64_t whole = 0;
  uint64_t refused = 0;
  uint64_t last = 0;
  {
    FullMachine m(20);
    const uint64_t first = m.fs.operations();
    REQUIRE_OK(m.db->backup(kTarget));
    last = m.fs.operations() - first;
  }
  CHECK(last > 20);
  for (uint64_t seed = 1; seed <= 4; ++seed) {
    for (uint64_t n = kFastBuild ? 1 : seed; n <= last; n += kFastBuild ? 1 : 4) {
      CAPTURE(seed);
      CAPTURE(n);
      FullMachine m(20, seed);
      const std::string before = contents(*m.db);
      m.fs.crash_at(m.fs.operations() + n);
      CHECK_FALSE(m.db->backup(kTarget).ok());
      if (seed == 1) {
        m.process_kill();
      } else {
        m.power_cut();
      }
      REQUIRE_OK(m.open());
      CHECK(contents(*m.db) == before);
      const bool is_whole = target_is_whole(m, before);
      whole += is_whole ? 1 : 0;
      refused += !is_whole && has_files(m) ? 1 : 0;
    }
  }
  MESSAGE("whole ", whole, ", refused ", refused);
  CHECK(whole > 0);
  CHECK(refused > 0);
}

TEST_CASE("a failed write, sync or read at any place of a backup never harms the source") {
  uint64_t operations = 0;
  uint64_t reads = 0;
  {
    FullMachine m(20);
    const uint64_t first = m.fs.operations();
    const uint64_t first_read = m.fs.reads();
    REQUIRE_OK(m.db->backup(kTarget));
    operations = m.fs.operations() - first;
    reads = m.fs.reads() - first_read;
  }
  const auto fail = [&](uint64_t n, uint64_t more, bool in_reads) {
    CAPTURE(n);
    CAPTURE(more);
    CAPTURE(in_reads);
    FullMachine m(20);
    const std::string before = contents(*m.db);
    for (const uint64_t at : {n, n + more}) {
      if (in_reads) m.fs.fail_read_at(m.fs.reads() + at);
      if (!in_reads) m.fs.fail_write_at(m.fs.operations() + at);
    }
    const Status status = m.db->backup(kTarget);
    m.fs.fail_write_at(0);
    m.fs.fail_read_at(0);
    CHECK_FALSE(m.db->stats().read_only);
    CHECK(contents(*m.db) == before);
    const bool cleaned = status.message().find("deleted. Try again") != std::string::npos;
    if (cleaned) CHECK_FALSE(has_files(m));
    const bool whole = target_is_whole(m, before);
    if (status.ok()) CHECK(whole);
    if (!status.ok() && has_files(m)) CHECK(status.message().find("Delete this folder") != std::string::npos);
    m.put("after", 1);
    REQUIRE_OK(m.db->backup("second try"));
  };
  const uint64_t step = kFastBuild ? 1 : 5;
  for (const uint64_t more : {uint64_t{0}, uint64_t{1}, uint64_t{3}}) {
    for (uint64_t n = 1 + more % step; n <= operations; n += step) fail(n, more, false);
  }
  for (uint64_t n = 1; n <= reads; n += step) fail(n, 0, true);
}

TEST_CASE("a disk that gets full at any place of a backup never harms the source") {
  uint64_t taken = 0;
  uint64_t needed = 0;
  {
    FullMachine m(20);
    m.fs.set_capacity(uint64_t{1} << 30);
    const uint64_t before = must(m.fs.free_space("db"));
    taken = (uint64_t{1} << 30) - before;
    REQUIRE_OK(m.db->backup(kTarget));
    needed = before - must(m.fs.free_space("db"));
  }
  uint64_t refused = 0;
  for (uint64_t more = 0; more <= 2 * needed; more += kBlockSize) {
    CAPTURE(more);
    FullMachine m(20);
    const std::string before = contents(*m.db);
    m.fs.set_capacity(taken + more);
    const Status status = m.db->backup(kTarget);
    refused += status.ok() ? 0 : 1;
    CHECK_FALSE(m.db->stats().read_only);
    CHECK(contents(*m.db) == before);
    m.fs.set_capacity(uint64_t{1} << 30);
    CHECK(target_is_whole(m, before) == status.ok());
    m.put("after", 1);
  }
  CHECK(refused > 5);
}

TEST_CASE("a backup while four threads write is the state at one seq" * doctest::timeout(120)) {
  Options options = manual_options();
  options.manual = false;
  options.flush_bytes = 20'000;
  DocsMachine m(3, options);
  struct Write {
    std::string id;
    int n;  // -1 is a delete
  };
  std::mutex mutex;  // protects writes
  std::map<uint64_t, Write> writes;
  std::atomic<bool> stop{false};
  std::vector<std::thread> writers;
  for (int writer = 0; writer < 4; ++writer) {
    writers.emplace_back([&, writer] {
      for (int n = 0; !stop; ++n) {
        const std::string id = "w" + std::to_string(writer) + "-" + std::to_string(n * 7 % 40);
        const bool remove = n % 5 == 4;
        const WriteResult result = remove ? m.remove(id, Durability::kOs) : m.put(id, n, Durability::kOs);
        if (remove && result.deleted == 0) continue;  // there was no such row, so this was no request
        const std::lock_guard guard(mutex);
        writes[result.seq] = {id, remove ? -1 : n};
      }
    });
  }
  const int runs = 8;
  for (int i = 0; i < runs; ++i) {
    const uint64_t flushed = m.db->stats().flushed_seq;
    REQUIRE_OK(m.db->backup(kTarget + std::to_string(i)));
    while (m.db->stats().flushed_seq == flushed) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  stop = true;
  for (std::thread& writer : writers) writer.join();
  uint64_t last = 0;
  for (int i = 0; i < runs; ++i) {
    CAPTURE(i);
    const auto copy = must(open_target(m, kTarget + std::to_string(i)));
    const uint64_t seq = copy->stats().seq;
    CHECK(seq > last);
    last = seq;
    std::map<std::string, std::string> expected;
    for (const auto& [at, write] : writes) {
      if (at > seq) break;
      expected.erase(write.id);
      if (write.n >= 0) expected[write.id] = describe(numbered_row(write.id, write.n));
    }
    std::map<std::string, std::string> found;
    ListRequest request;
    request.include = kAll;
    request.limit = 1000;
    for (const Row& row : must(copy->list("docs", request)).rows) found[row.id] = describe(row);
    CHECK(found == expected);
    CHECK((i == 0 || expected.size() > 20));
  }
}

}  // namespace vw::test
