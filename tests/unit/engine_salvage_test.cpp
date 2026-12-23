// salvage(): a good database comes back complete and without a problem line. The source never
// changes, and the target is a new database or nothing.
#include <sys/stat.h>

#include <filesystem>

#include "base/plant.h"
#include "build_kind.h"
#include "engine_test_full.h"
#include "engine_test_other_fs.h"
#include "engine_test_salvage.h"
#include "fs/look_lock.h"

namespace vw::test {
namespace {

constexpr uint32_t kLargeRows = kFastBuild ? 5'000 : 100;  // 160 MB, or 3 MB

// Checks that a salvage of the folder "db" gives this content and no problem line.
void check_good(Machine& m, const std::string& expected, uint64_t rows) {
  const auto before = m.disk();
  const SalvageReport report = must(salvage(m.env, "db", "new"));
  CHECK_MESSAGE(report.problems.empty(), all_lines(report));
  CHECK(report.rows == rows);
  CHECK(m.disk() == before);
  const auto copy = must(Database::open(m.env, "new", manual_options()));
  CHECK(contents(*copy) == expected);
}

}  // namespace

TEST_CASE("salvage of a good database gives every row and no problem line") {
  SalvageMachine m;
  m.fill();
  const std::string expected = contents(*m.db);
  const SalvageReport report = m.salvage_all();
  CHECK_MESSAGE(report.problems.empty(), all_lines(report));
  CHECK(report.notes.empty());  // the database was closed
  CHECK(contents(*m.saved) == expected);
  CHECK(m.numbers() == m.expected());
  // It is a normal database: it takes writes, and everything of it is safe.
  must(m.saved->put("docs", {numbered_row("later", 1)}));
  m.saved.reset();
  m.fs.power_cut();
  CHECK(must(Database::open(m.env, "new", manual_options()))->stats().collections.at("docs").rows == report.rows + 1);
}

TEST_CASE("salvage of a database that was killed, with several logs, several collections and changed fields") {
  FullMachine m;
  must(m.db->create_collection(docs_spec("other")));
  must(m.db->flush());
  must(m.db->put("other", {numbered_row("a", 1), numbered_row("b", 2)}));
  must(m.db->flush());
  SchemaChange add;
  add.add_vector = VectorFieldSpec{"second", 3, Metric::kDot, "model"};
  must(m.db->change_schema("other", add));
  SchemaChange text;
  text.add_text = "title";
  must(m.db->change_schema("other", text));
  must(m.db->flush());
  must(m.db->put("other", {{"c", {{"second", {1, 2, 3}}}, {{"title", "t"}}, {}}}));
  SchemaChange change;
  change.default_vector = "second";
  change.force = true;
  must(m.db->change_schema("other", change));
  SchemaChange drop;
  drop.drop_vector = "v";
  must(m.db->change_schema("other", drop));
  must(m.db->flush());
  must(m.db->create_collection(docs_spec("gone")));
  must(m.db->put("gone", {numbered_row("x", 1)}));
  must(m.db->flush());
  must(m.db->drop_collection("gone"));
  must(m.db->create_collection(docs_spec("empty")));
  const std::string expected = contents(*m.db);
  uint64_t rows = 0;
  for (const auto& [name, stats] : m.db->stats().collections) rows += stats.rows;
  m.process_kill();
  check_good(m, expected, rows);
}

TEST_CASE("an empty database is salvaged too") {
  Machine m;
  REQUIRE_OK(m.open());
  REQUIRE_OK(m.db->close());
  check_good(m, "", 0);
}

TEST_CASE("a source that is open is refused, and one without a LOCK file is taken") {
  SalvageMachine m;
  m.fill();
  const auto before = m.disk();
  CHECK_CODE(salvage(m.env, "db", "new").status(), Code::kLocked);
  CHECK(m.disk() == before);
  CHECK_CODE(m.fs.list("new").status(), Code::kNotFound);
  m.close();
  REQUIRE_OK(m.fs.remove("db/LOCK"));
  CHECK(m.salvage_all().problems.empty());
  CHECK_FALSE(m.fs.content("db/LOCK").has_value());
}

namespace {

// Tries to take the lock of the source at the creation of each file.
class OpenDuringFs final : public OtherFs {
 public:
  OpenDuringFs(Fs& disk, std::string source) : OtherFs(disk), source_(std::move(source)) {}
  Result<std::unique_ptr<File>> create(const std::string& path) override {
    ++tried;
    refused += disk_.lock(source_, "a second program").status().code() == Code::kLocked ? 1 : 0;
    return OtherFs::create(path);
  }
  int tried = 0;
  int refused = 0;

 private:
  const std::string source_;
};

}  // namespace

TEST_CASE("nobody can open the source during a salvage") {
  const TempFolder folder;
  const std::string source = join_path(folder.path(), "db");
  auto db = must(Database::open(real_env(), source, manual_options()));
  must(db->create_collection(docs_spec()));
  REQUIRE_OK(db->close());
  db.reset();
  auto lock = must(look_lock(real_env().fs, source));  // what salvage does first
  CHECK_CODE(Database::open(real_env(), source, manual_options()).status(), Code::kLocked);
  CHECK_CODE(salvage(real_env(), source, join_path(folder.path(), "new")).status(), Code::kLocked);
  lock.reset();
  OpenDuringFs fs(real_env().fs, source);
  Env env{fs, real_env().clock, real_env().random};
  must(salvage(env, source, join_path(folder.path(), "new")));
  CHECK(fs.tried >= 2);
  CHECK(fs.refused == fs.tried);
}

TEST_CASE("the target must be new or empty, and outside of the source") {
  SalvageMachine m;
  m.fill();
  m.close();
  const auto before = m.disk();
  CHECK_CODE(salvage(m.env, "db", "").status(), Code::kInvalidArgument);
  CHECK_CODE(salvage(m.env, "db", "db").status(), Code::kInvalidArgument);
  CHECK_CODE(salvage(m.env, "db/", "db/new").status(), Code::kInvalidArgument);
  REQUIRE_OK(m.fs.create_folder("used"));
  REQUIRE_OK(must(m.fs.create("used/notes.txt"))->write_at(0, bytes_of("x")));
  CHECK_CODE(salvage(m.env, "db", "used").status(), Code::kAlreadyExists);
  CHECK(must(m.fs.list("used")) == std::vector<std::string>{"notes.txt"});
  CHECK(m.disk() == before);
  REQUIRE_OK(m.fs.create_folder("empty"));
  CHECK(m.salvage_all("empty").problems.empty());
}

TEST_CASE("salvage refuses a target that other users can write to, and changes no file, on the real disk") {
  const TempFolder folder;
  const std::string source = join_path(folder.path(), "db");
  auto db = must(Database::open(real_env(), source, manual_options()));
  must(db->create_collection(docs_spec()));
  must(db->put("docs", {numbered_row("a", 1)}));
  const std::string expected = contents(*db);
  REQUIRE_OK(db->close());
  db.reset();
  const std::string target = join_path(folder.path(), "shared");
  REQUIRE_OK(real_env().fs.create_folder(target));
  for (const mode_t mode : {mode_t{0777}, mode_t{0720}, mode_t{0702}}) {
    REQUIRE(::chmod(target.c_str(), mode) == 0);
    const auto changed = std::filesystem::last_write_time(target);
    CHECK_CODE(salvage(real_env(), source, target).status(), Code::kInvalidArgument);
    CHECK(std::filesystem::last_write_time(target) == changed);  // no file was there for a moment
  }
  REQUIRE(::chmod(target.c_str(), 0700) == 0);
  std::map<std::string, std::filesystem::file_time_type> times;
  for (const auto& entry : std::filesystem::directory_iterator(source)) times[entry.path().filename()] = entry.last_write_time();
  const auto folder_time = std::filesystem::last_write_time(source);
  const SalvageReport report = must(salvage(real_env(), source, target));
  CHECK(report.problems.empty());
  for (const auto& entry : std::filesystem::directory_iterator(source)) CHECK(times.at(entry.path().filename()) == entry.last_write_time());
  CHECK(std::filesystem::last_write_time(source) == folder_time);
  CHECK(contents(*must(Database::open(real_env(), target, manual_options()))) == expected);
}

TEST_CASE("a folder without a database gives an error and no target") {
  Machine m;
  CHECK_CODE(salvage(m.env, "missing", "new").status(), Code::kNotFound);
  REQUIRE_OK(m.fs.create_folder("db"));
  REQUIRE_OK(must(m.fs.create("db/notes.txt"))->write_at(0, bytes_of("x")));
  CHECK_CODE(salvage(m.env, "db", "new").status(), Code::kNotFound);
  CHECK_CODE(m.fs.list("new").status(), Code::kNotFound);
}

TEST_CASE("a fault of the new disk ends the salvage: no half database stays, and the source is the same") {
  SalvageMachine m;
  m.fill();
  m.close();
  const auto before = m.disk();
  const uint64_t start = m.fs.operations();
  CHECK(must(salvage(m.env, "db", "good")).problems.empty());
  const uint64_t operations = m.fs.operations() - start;
  REQUIRE(operations > 20);
  uint64_t failed = 0;
  for (uint64_t i = 1; i <= operations; ++i) {
    CAPTURE(i);
    const std::string target = "try" + std::to_string(i);
    if (i % 2 == 0) m.fs.fail_write_at(m.fs.operations() + i);
    else m.fs.fail_sync_at(m.fs.operations() + i);
    const auto report = salvage(m.env, "db", target);
    CHECK(m.disk() == before);
    if (report.ok()) {
      CHECK(contents(*must(Database::open(m.env, target, manual_options()))) == contents(*must(Database::open(m.env, "good", manual_options()))));
      continue;
    }
    ++failed;
    CHECK_FALSE(m.fs.content(target + "/MANIFEST").has_value());
  }
  CHECK(failed > operations / 3);
}

TEST_CASE("a full disk ends the salvage with an error") {
  SalvageMachine m;
  m.fill();
  m.close();
  uint64_t used = 0;
  for (const auto& [name, bytes] : m.disk()) used += bytes.size();
  m.fs.set_capacity(used + 20'000);
  const Status status = salvage(m.env, "db", "new").status();
  CHECK_CODE(status, Code::kResourceExhausted);
  // A disk without any space can refuse the delete too. Then the message says that files are left.
  const bool deleted = !m.fs.list("new").ok();
  CHECK_MESSAGE(status.message().find(deleted ? "The new files were deleted" : "Files are left in new") != std::string::npos, status.to_string());
}

TEST_CASE("more data than two memtables can hold") {
  Machine m;
  REQUIRE_OK(m.open());
  CollectionSpec spec;
  spec.name = "docs";
  spec.vectors = {{"v", 8192, Metric::kDot, ""}};
  must(m.db->create_collection(spec));
  for (uint32_t i = 0; i < kLargeRows; i += 100) {
    std::vector<Row> batch;
    for (uint32_t k = i; k < i + 100; ++k) batch.push_back({std::to_string(k), {{"v", std::vector<float>(8192, static_cast<float>(k + 1))}}, {}, {}});
    must(m.db->put("docs", batch));
    if (i % 1000 == 0) must(m.db->flush());
  }
  REQUIRE_OK(m.db->close());
  const SalvageReport report = must(salvage(m.env, "db", "new"));
  CHECK(report.problems.empty());
  CHECK(report.rows == kLargeRows);
}

TEST_CASE("the caller gives the memory budget of a salvage") {
  constexpr uint64_t kBudget = uint64_t{8} << 20;
  SalvageMachine m;
  std::string text;
  while (text.size() < 20'000) text += "word" + std::to_string(text.size() % 97) + " ";
  for (int i = 0; i < 1000; i += 100) {  // 20 MB of texts
    std::vector<Row> rows;
    for (int k = i; k < i + 100; ++k) rows.push_back({SalvageMachine::row_name(k), {}, {{"body", text}}, {}});
    must(m.db->put("docs", rows));
  }
  m.close();
  // A flush gives the memory of the texts back. So a small budget is enough for them.
  const SalvageReport report = must(salvage(m.env, "db", "new", kBudget));
  CHECK_MESSAGE(report.problems.empty(), all_lines(report));
  CHECK(report.rows == 1000);
  // The vectors of a database stay in memory. If they do not fit, there is no new database.
  REQUIRE_OK(m.open());
  CollectionSpec spec;
  spec.name = "vectors";
  spec.vectors = {{"v", 4096, Metric::kDot, ""}};
  must(m.db->create_collection(spec));
  for (int i = 0; i < 1000; i += 100) must(m.db->put("vectors", large_rows(i, 100, 4096)));  // 16 MB
  m.close();
  const Status status = salvage(m.env, "db", "small", kBudget).status();
  CHECK_CODE(status, Code::kResourceExhausted);
  CHECK_CODE(m.fs.list("small").status(), Code::kNotFound);
  CHECK(must(salvage(m.env, "db", "normal")).rows == 2000);
}

}  // namespace vw::test
