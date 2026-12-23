// check_folder(): it lists every fault, it says what an open would do, and it never writes. Each test
// compares its judgement with a real open of a copy.
#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <random>
#include <set>

#include "base/plant.h"
#include "build_kind.h"
#include "engine_test_full.h"
#include "engine_test_salvage.h"
#include "fs/look_lock.h"
#include "wal/remains.h"

namespace vw::test {
namespace {

using Files = std::map<std::string, Bytes>;

void write_files(Machine& m, const Files& files) {
  REQUIRE_OK(m.fs.create_folder("db"));
  for (const auto& [name, bytes] : files) REQUIRE_OK(must(m.fs.create("db/" + name))->write_at(0, bytes));
}

bool has(const std::vector<std::string>& lines, const std::string& start, const std::string& text = "") {
  return std::ranges::any_of(lines, [&](const std::string& line) { return line.starts_with(start) && line.find(text) != std::string::npos; });
}
std::string joined(const CheckReport& report) {
  std::string out = "open: " + report.open_error + "\n";
  for (const std::string& line : report.problems) out += "problem: " + line + "\n";
  for (const std::string& line : report.notes) out += "note: " + line + "\n";
  return out;
}

bool has_open_end(const CheckReport& report, const std::string& text = "") {
  return std::ranges::any_of(report.notes, [&](const std::string& note) {
    return note.find(": the last log has no clean end. ") != std::string::npos && note.find(text) != std::string::npos;
  });
}

// A real open of a copy must do what the report says.
// Returns the last seq after the open, or nothing if it was refused.
std::optional<uint64_t> compare_with_open(const Files& files, const CheckReport& report) {
  Machine copy;
  write_files(copy, files);
  // The drop of a collection can be only in the log. Then an open deletes files of the manifest too.
  std::set<std::string> live;
  if (const auto manifest = store::read_manifest(copy.fs, "db"); manifest.ok()) {
    for (const store::SegmentEntry& entry : manifest->segments) {
      live.insert(store::file_name(store::FileKind::kSegment, entry.number));
      for (const auto& [field, number] : entry.graphs) live.insert(store::file_name(store::FileKind::kGraph, number));
    }
  }
  const Status opened = copy.open();
  CAPTURE(joined(report));
  CHECK(report.open_error == (opened.ok() ? "" : opened.to_string()));
  if (!opened.ok()) {
    CHECK_FALSE(report.ok());
    return std::nullopt;
  }
  const std::vector<std::string> left = copy.files();
  for (const auto& [name, bytes] : files) {
    const bool gone = std::ranges::find(left, name) == left.end();
    const bool noted = has(report.notes, name + " does not belong");
    if (noted) CHECK_MESSAGE(gone, name);
    if (gone && !name.ends_with(".wal")) CHECK_MESSAGE((noted || live.contains(name)), name);
  }
  const RecoveryReport open = copy.db->stats().recovery;
  CHECK(has(report.notes, "The logs hold ") == (open.replayed_requests > 0));
  CHECK(has(report.notes, "", ": the end is torn from byte " + std::to_string(open.dropped_at)) == !open.dropped_file.empty());
  const uint64_t seq = copy.db->stats().seq;
  if (has_open_end(report)) CHECK_MESSAGE(has_open_end(report, "requests after seq " + std::to_string(seq) + " are lost"), joined(report));
  return seq;
}

// Checks the folder "db" of this machine. The disk must not change.
CheckReport check_and_compare(Machine& m) {
  const Files before = m.disk();
  const uint64_t operations = m.fs.operations();
  const CheckReport report = must(check_folder(m.env, "db"));
  CHECK(m.fs.operations() == operations);
  CHECK(m.disk() == before);
  static_cast<void>(compare_with_open(before, report));
  return report;
}
CheckReport check_files_of(const Files& files) {
  Machine m;
  write_files(m, files);
  return check_and_compare(m);
}

// Segments with marks, a graph, several live logs, and a drop that is only in the log.
Files full_folder() {
  FullMachine m(300);
  m.process_kill();
  return m.disk();
}
std::vector<std::string> names_with(const Files& files, const std::string& ending) {
  std::vector<std::string> out;
  for (const auto& [name, bytes] : files) {
    if (name.ends_with(ending)) out.push_back(name);
  }
  return out;
}

}  // namespace

TEST_CASE("the check of a good folder: no problem, and the notes say what an open writes") {
  SalvageMachine m;
  m.fill();
  m.close();
  const CheckReport report = check_and_compare(m);
  CHECK(report.ok());
  CHECK_MESSAGE(has(report.notes, "The logs hold 6 requests"), joined(report));
  CHECK(report.notes.size() == 1);
  CHECK(check_files_of(full_folder()).ok());
}

TEST_CASE("the check of a folder lists every fault, not only the first") {
  Files files = full_folder();
  std::vector<std::string> bad = names_with(files, ".seg");
  REQUIRE(bad.size() == 2);
  bad.push_back(names_with(files, ".graph").at(0));
  bad.push_back(names_with(files, ".wal").at(0));
  for (const std::string& name : bad) files[name].at(kBlockSize + 20) ^= 1;
  const CheckReport report = check_files_of(files);
  CHECK_FALSE(report.ok());
  for (const std::string& name : bad) CHECK_MESSAGE(has(report.problems, name + ": "), joined(report));
  CHECK_MESSAGE(has(report.problems, bad[0] + ": bytes 4096 to ", "are damaged"), joined(report));
}

TEST_CASE("a damaged graph is a fault, although an open works") {
  Files files = full_folder();
  const std::string graph = names_with(files, ".graph").at(0);
  SUBCASE("damaged") { files[graph].at(kBlockSize + 5) ^= 1; }
  SUBCASE("missing") { files.erase(graph); }
  const CheckReport report = check_files_of(files);
  CHECK(report.open_error.empty());
  REQUIRE(report.problems.size() == 1);
  CHECK_MESSAGE(has(report.problems, graph + ": ", "an open ignores this graph and builds a new one"), joined(report));
}

TEST_CASE("the check of a folder without a manifest, without a database, or without itself") {
  Files files = full_folder();
  SUBCASE("lost manifest") {
    files.erase("MANIFEST");
    CHECK(has(check_files_of(files).problems, "MANIFEST: the file is missing"));
  }
  SUBCASE("damaged manifest") {
    files["MANIFEST"].at(kBlockSize + 5) ^= 1;
    CHECK(has(check_files_of(files).problems, "MANIFEST: "));
  }
  SUBCASE("no database yet") {
    for (const Files& empty : {Files{}, Files{{"LOCK", {}}}, Files{{"LOCK", {}}, {"MANIFEST.tmp", bytes_of("half")}}}) {
      const CheckReport report = check_files_of(empty);
      CHECK(report.ok());
      CHECK(has(report.notes, "The folder holds no database yet"));
    }
  }
  SUBCASE("no folder") {
    Machine m;
    CHECK_CODE(check_folder(m.env, "db").status(), Code::kNotFound);
    CHECK_CODE(m.fs.list("db").status(), Code::kNotFound);
  }
}

TEST_CASE("the check of a folder names a torn end and files that an open deletes") {
  Files files = full_folder();
  const std::string last = names_with(files, ".wal").back();
  Bytes torn(3 * kBlockSize, 7);
  files[last].insert(files[last].end(), torn.begin(), torn.end());
  files["00009998.seg"] = bytes_of("an old segment");
  files["00009999.graph"] = {};
  const CheckReport report = check_files_of(files);
  CHECK_MESSAGE(report.ok(), joined(report));
  CHECK_MESSAGE(has(report.notes, last + ": the end is torn from byte ", "An open drops 12288 bytes"), joined(report));
  CHECK(has(report.notes, "00009998.seg does not belong to the database. An open deletes it"));
  CHECK(has(report.notes, "00009999.graph does not belong"));
}

TEST_CASE("a database that was closed has a clean end, whatever it did before") {
  const std::vector<std::pair<std::string, std::function<void(DocsMachine&)>>> histories = {
      {"nothing", [](DocsMachine&) {}},
      {"rows", [](DocsMachine& m) { m.put("a", 1); }},
      {"a flush at the end", [](DocsMachine& m) { m.put("a", 1); must(m.db->flush()); }},
      {"a session that only reads", [](DocsMachine& m) { m.put("a", 1); REQUIRE_OK(m.db->close()); REQUIRE_OK(m.open()); }},
      {"a backup", [](DocsMachine& m) { m.put("a", 1); REQUIRE_OK(m.db->backup("copy")); }},
  };
  for (const auto& [name, history] : histories) {
    CAPTURE(name);
    DocsMachine m;
    history(m);
    CHECK(has_open_end(check_files_of(m.disk())));  // it is still open here
    REQUIRE_OK(m.db->close());
    m.db.reset();
    const CheckReport report = check_and_compare(m);
    CHECK(report.ok());
    CHECK_MESSAGE(!has_open_end(report), joined(report));
    if (name == "a backup") CHECK_FALSE(has_open_end(must(check_folder(m.env, "copy"))));
  }
}

TEST_CASE("the last log is cut anywhere: a fault after a close, and after a kill a note with the last seq that is left") {
  for (const bool closed : {true, false}) {
    CAPTURE(closed);
    SalvageMachine m;
    m.fill();
    if (closed) m.close();
    else m.process_kill();
    const Files files = m.disk();
    const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
    const std::string last = names_with(files, ".wal").back();
    const auto log = must(wal::find_remains(*must(m.fs.open_read("db/" + last)), wal::log_number(last), {manifest.database_id, manifest.secret}));
    REQUIRE(log.groups.size() == (closed ? 7 : 6));  // six requests, and the seal of the close
    CHECK((log.groups.back().header.count == 0) == closed);
    CHECK(has_open_end(check_files_of(files)) == !closed);
    for (const wal::FoundGroup& group : log.groups) {
      // At the border, in the group behind the border, and in the header of the file.
      for (const uint64_t size : {group.at, group.at + 1, group.at + 20, uint64_t{1000}}) {
        CAPTURE(size);
        Files cut = files;
        cut[last].resize(size);
        Machine copy;
        write_files(copy, cut);
        const CheckReport report = must(check_folder(copy.env, "db"));
        const auto seq = compare_with_open(cut, report);
        if (closed || (size < kBlockSize && wal::log_number(last) == manifest.oldest_log)) {
          CHECK_FALSE(report.ok());  // the manifest proves the last group, or that this header was complete
          continue;
        }
        CHECK_MESSAGE(report.ok(), joined(report));
        CHECK_MESSAGE(has_open_end(report), joined(report));
        if (size == group.at) CHECK(seq == group.header.first_seq - 1);
      }
    }
  }
}

TEST_CASE("files that are good one by one, but not together, are a fault") {
  Files files = full_folder();
  const auto logs = names_with(files, ".wal");
  REQUIRE(logs.size() >= 3);
  files.erase(logs.at(1));
  const CheckReport report = check_files_of(files);
  CHECK_FALSE(report.ok());
  CHECK_FALSE(report.open_error.empty());
}

TEST_CASE("somebody has the folder open: locked, and the message says how to check a server") {
  SalvageMachine m;
  m.fill();
  const auto before = m.disk();
  const Status status = check_folder(m.env, "db").status();
  CHECK_CODE(status, Code::kLocked);
  CHECK(status.message().find("POST /v1/admin/check") != std::string::npos);
  CHECK(m.disk() == before);
  m.close();
  const auto other = must(look_lock(m.env.fs, "db"));
  CHECK_CODE(check_folder(m.env, "db").status(), Code::kLocked);
}

namespace {

// "here" is a name that only full_path() knows, as "db" would be after a chdir(). Every call that
// writes is an error.
struct NamedFs : Fs {
  explicit NamedFs(Fs& disk) : disk_(disk) {}
  Result<std::string> full_path(const std::string& folder) override {
    ++calls;
    return folder == "here" ? "db" : folder;
  }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override { return disk_.lock(folder, note); }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override { return disk_.open_read(path); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return disk_.list(folder); }
  Result<uint64_t> free_space(const std::string& folder) override { return disk_.free_space(folder); }
  Result<std::unique_ptr<File>> create(const std::string&) override { return refused(); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string&) override { return refused(); }
  Status rename(const std::string&, const std::string&) override { return refused(); }
  Status remove(const std::string&) override { return refused(); }
  Status create_folder(const std::string&) override { return refused(); }
  Status remove_folder(const std::string&) override { return refused(); }
  Status sync_folder(const std::string&) override { return refused(); }
  int calls = 0;

 private:
  static Status refused() {
    FAIL_CHECK("the check asked for a change of the disk");
    return {Code::kInternal, "a write"};
  }
  Fs& disk_;
};

}  // namespace

TEST_CASE("the check asks once for the full name of the folder, and uses only this name") {
  SalvageMachine m;
  m.fill();
  m.close();
  NamedFs fs(m.fs);
  Env env{fs, m.clock, m.random};
  CHECK(must(check_folder(env, "here/")).ok());
  CHECK(fs.calls == 1);
}

TEST_CASE("the check of a folder on the real disk changes no file and creates none") {
  const TempFolder folder;
  const std::string path = join_path(folder.path(), "db");
  {
    const auto db = must(Database::open(real_env(), path, manual_options()));
    must(db->create_collection(docs_spec()));
    must(db->put("docs", {numbered_row("a", 1)}));
    REQUIRE_OK(db->close());
  }
  const auto read_all = [&] {
    Files out;
    for (const std::string& name : must(real_env().fs.list(path))) {
      const auto file = must(real_env().fs.open_read(join_path(path, name)));
      Bytes bytes(must(file->size()));
      REQUIRE_OK(read_exact(*file, 0, bytes));
      out[name] = bytes;
    }
    return out;
  };
  const Files before = read_all();
  const CheckReport report = must(check_folder(real_env(), path + "/"));
  CHECK(report.ok());
  CHECK(read_all() == before);
  CHECK(must(Database::open(real_env(), path, manual_options()))->stats().collections.at("docs").rows == 1);
}

namespace {

// Every kind of write that a database does. Stops at the first error.
Status work(Machine& m) {
  VW_TRY(m.open());
  VW_TRY(m.db->create_collection(docs_spec()).status());
  VW_TRY(m.db->put("docs", {numbered_row("a", 1), numbered_row("b", 2), numbered_row("c", 3)}).status());
  VW_TRY(m.db->flush().status());
  VW_TRY(m.db->remove("docs", {"a"}).status());
  VW_TRY(m.db->put("docs", {numbered_row("b", 4)}, Durability::kOs).status());
  VW_TRY(m.db->flush().status());
  VW_TRY(m.db->put("docs", {numbered_row("d", 5)}).status());
  VW_TRY(m.db->drop_collection("docs").status());
  VW_TRY(m.db->close());
  VW_TRY(m.open());
  return m.db->close();
}

}  // namespace

TEST_CASE("after a crash at every operation, the check changes nothing, finds no fault and agrees with an open") {
  uint64_t last = 0;
  {
    Machine m;
    REQUIRE_OK(work(m));
    last = m.fs.operations();
  }
  REQUIRE(last > 50);
  uint64_t with_notes = 0;
  for (uint64_t seed = 1; seed <= (kFastBuild ? 4 : 2); ++seed) {
    for (uint64_t at = 1; at <= last; ++at) {
      CAPTURE(seed);
      CAPTURE(at);
      Machine m(seed);
      m.fs.crash_at(at);
      REQUIRE_FALSE(work(m).ok());
      if (seed == 1) m.process_kill();
      else m.power_cut();
      if (!m.fs.list("db").ok()) {
        CHECK_CODE(check_folder(m.env, "db").status(), Code::kNotFound);
        continue;
      }
      const CheckReport report = check_and_compare(m);
      CHECK_MESSAGE(report.ok(), joined(report));
      with_notes += report.notes.empty() ? 0 : 1;
    }
  }
  CHECK(with_notes > last / 2);
}

TEST_CASE("200 random damages: the check changes nothing and agrees with an open") {
  const uint64_t seed = seed_or(1);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  // Both were closed. So without a note, every request must still be there.
  std::array<Files, 2> bases;
  std::array<uint64_t, 2> seqs{};
  {
    SalvageMachine m;
    m.fill();
    m.add_dropped_collection();
    seqs[0] = m.db->stats().seq;
    m.close();
    bases[0] = m.disk();
    FullMachine full;
    seqs[1] = full.db->stats().seq;
    REQUIRE_OK(full.db->close());
    bases[1] = full.disk();
  }
  int refused = 0;
  int faults = 0;
  for (int run = 0; run < (kFastBuild ? 200 : 50); ++run) {
    CAPTURE(run);
    const size_t base = random() % 2;
    Files files = bases[base];
    files.erase("LOCK");
    std::string flipped;  // the only damage of this run, if it is one bit
    const uint64_t count = 1 + random() % 3;
    for (uint64_t i = 0; i < count; ++i) {
      auto file = files.begin();
      std::advance(file, random() % files.size());
      Bytes& bytes = file->second;
      const uint64_t at = bytes.empty() ? 0 : random() % bytes.size();
      const uint64_t kind = random() % 5;
      if (kind == 0) files.erase(file);
      else if (kind == 1) bytes.resize(at);
      else if (kind == 2) std::ranges::fill(std::span(bytes).subspan(at, std::min<size_t>(bytes.size() - at, random() % 9000)), uint8_t{0});
      else if (!bytes.empty()) {
        bytes.at(at) ^= static_cast<uint8_t>(1U << (random() % 8));
        if (count == 1) flipped = file->first;
      }
    }
    const CheckReport report = check_files_of(files);
    const auto seq = compare_with_open(files, report);
    if (seq.has_value() && *seq != seqs[base]) CHECK_MESSAGE(has_open_end(report), joined(report));
    refused += report.open_error.empty() ? 0 : 1;
    faults += report.ok() ? 0 : 1;
    if (!flipped.empty() && !flipped.ends_with(".wal")) CHECK_MESSAGE(has(report.problems, flipped + ": "), joined(report));
  }
  CHECK(refused > 10);
  CHECK(faults > refused);  // a damaged graph does not stop an open
}

}  // namespace vw::test
