// salvage() with damaged logs: the groups behind the damage come back, and the report says what is
// missing.
#include <algorithm>
#include <cstring>

#include "base/plant.h"
#include "engine/request.h"
#include "engine/salvage_fs.h"
#include "engine_test_salvage.h"
#include "wal/layout.h"
#include "wal/remains.h"

namespace vw::test {
namespace {

// The groups of the newest log with requests.
struct LogMachine : SalvageMachine {
  explicit LogMachine(bool closed = true) {
    fill();
    if (closed) close();
    else process_kill();
    manifest = must(store::read_manifest(fs, "db"));
    name = wal::log_name(manifest.oldest_log);
    const auto file = must(fs.open_read("db/" + name));
    groups = must(wal::find_remains(*file, manifest.oldest_log, {manifest.database_id, manifest.secret})).groups;
    std::erase_if(groups, [](const wal::FoundGroup& group) { return group.header.count == 0; });
    REQUIRE(groups.size() == 6);
  }
  void destroy(size_t index) { fs.overwrite("db/" + name, groups.at(index).at, Bytes(kBlockSize)); }
  store::Manifest manifest;
  std::string name;
  std::vector<wal::FoundGroup> groups;
};

}  // namespace

TEST_CASE("a damaged group in the middle of the log: the groups behind it still count") {
  LogMachine m;
  m.destroy(0);  // row 5 = 2005 and "logged 1"
  const SalvageReport report = m.salvage_all();
  auto expected = m.expected();
  expected.erase("logged 1");
  CHECK(m.numbers() == expected);
  CHECK(has_line(report, m.name + ": bytes " + std::to_string(m.groups[0].at) + " to " + std::to_string(m.groups[1].at - 1) + " are damaged"));
  CHECK(report.problems.size() == 2);
  CHECK(report.problems.back().starts_with(kOlderRows));
}

TEST_CASE("the report counts the lost requests, and a lost write shows the older row") {
  LogMachine m;
  m.destroy(3);  // row 1 = 3001 and "logged 3"
  m.destroy(4);
  const SalvageReport report = m.salvage_all();
  CHECK(m.numbers().at(LogMachine::row_name(1)) == 1001);  // an older version, and the report warns
  CHECK_FALSE(m.numbers().contains("logged 4"));
  CHECK(m.numbers().at(LogMachine::row_name(5)) == 3005);
  CHECK(has_line(report, m.name, "are damaged. Lost: 2 requests"));
  CHECK(has_line(report, kOlderRows));
}

TEST_CASE("the end of the log is damaged") {
  LogMachine m(false);
  const auto bytes = m.fs.content("db/" + m.name)->size();
  m.fs.overwrite("db/" + m.name, m.groups[5].at, Bytes(bytes - m.groups[5].at));  // zeros to the end
  const SalvageReport report = m.salvage_all();
  CHECK(m.numbers().at(LogMachine::row_name(5)) == 2005);
  // The bytes look like the unused end of a log. Only the manifest of a close or a later group can know better.
  CHECK(m.manifest.durable_group < m.groups[5].header.group);
  CHECK(report.problems.empty());
  REQUIRE(report.notes.size() == 1);
  const auto& last = m.groups[4].header;
  CHECK(report.notes[0].starts_with(m.name + ": the last log has no clean end. "));
  CHECK_MESSAGE(report.notes[0].ends_with("requests after seq " + std::to_string(last.first_seq + last.count - 1) + " are lost"), report.notes[0]);
}

TEST_CASE("the last log is cut at a group border: a problem after a close, and after a kill the same note as in the check") {
  for (const bool closed : {true, false}) {
    for (size_t left = 0; left <= 6; ++left) {  // the requests are in 6 groups, and the seal comes after them
      CAPTURE(closed);
      CAPTURE(left);
      LogMachine m(closed);
      const uint64_t end = left < 6 ? m.groups[left].at : wal::round_up_to_block(m.groups[5].at + m.groups[5].bytes);
      uint64_t last_seq = m.manifest.flushed_seq;
      if (left > 0) last_seq = m.groups[left - 1].header.first_seq + m.groups[left - 1].header.count - 1;
      Bytes bytes = *m.fs.content("db/" + m.name);
      REQUIRE((bytes.size() > end || (!closed && left == 6)));
      bytes.resize(end);
      REQUIRE_OK(m.fs.remove("db/" + m.name));
      REQUIRE_OK(must(m.fs.create("db/" + m.name))->write_at(0, bytes));
      const CheckReport check = must(check_folder(m.env, "db"));
      const SalvageReport report = m.salvage_all();
      CHECK(check.ok() == !closed);
      if (closed) {
        CHECK_MESSAGE(has_line(report, m.name, "the log ends before the group " + std::to_string(m.manifest.durable_group)), all_lines(report));
        continue;
      }
      CHECK_MESSAGE(report.problems.empty(), all_lines(report));
      REQUIRE(report.notes.size() == 1);
      CHECK(std::ranges::find(check.notes, report.notes[0]) != check.notes.end());
      CHECK_MESSAGE(report.notes[0].ends_with("requests after seq " + std::to_string(last_seq) + " are lost"), report.notes[0]);
    }
  }
}

TEST_CASE("a seal after a pause is no close: salvage and the check of the folder have a note") {
  SalvageMachine m;
  m.write({{"a", 1}});
  m.clock.advance(300);
  REQUIRE_OK(m.db->run_step(Step::kSeal));
  m.process_kill();
  const std::string name = m.files_like(".wal").back();
  CHECK(has_line_in(must(check_folder(m.env, "db")).notes, name, "the last log has no clean end"));
  const SalvageReport report = m.salvage_all();
  CHECK(report.problems.empty());
  CHECK(has_line_in(report.notes, name, "the last log has no clean end"));
}

TEST_CASE("a newer log is cut in its header: salvage and the check of the folder say that requests can be lost") {
  for (const uint64_t size : {uint64_t{0}, uint64_t{1}, uint64_t{1000}, kBlockSize - 1}) {
    CAPTURE(size);
    SalvageMachine m;
    m.options.flush_bytes = 1;  // a new log starts after each put
    REQUIRE_OK(m.db->close());
    REQUIRE_OK(m.open());
    m.write({{"a", 1}});
    m.write({{"b", 2}});
    const uint64_t last_seq = m.db->stats().seq;
    m.erase({"a"});
    m.process_kill();
    const std::vector<std::string> logs = m.files_like(".wal");
    REQUIRE(logs.size() >= 2);
    const std::string name = logs.back();
    Bytes bytes = *m.fs.content("db/" + name);
    REQUIRE(bytes.size() > kBlockSize);  // the delete is in it
    bytes.resize(size);
    REQUIRE_OK(m.fs.remove("db/" + name));
    REQUIRE_OK(must(m.fs.create("db/" + name))->write_at(0, bytes));
    CHECK(has_line_in(must(check_folder(m.env, "db")).notes, name, "the last log has no clean end"));
    const SalvageReport report = m.salvage_all();
    CHECK(m.numbers().contains("a"));  // the delete is lost
    REQUIRE(report.notes.size() == 1);
    CHECK(report.notes[0] == name + ": this log cannot be read. Requests after seq " + std::to_string(last_seq) + " are lost if it had any");
  }
}

TEST_CASE("the manifest knows that a group was safe, and the log ends before it") {
  LogMachine m(false);
  m.manifest.durable_group = m.groups[5].header.group;
  ++m.manifest.generation;
  REQUIRE_OK(store::publish_manifest(m.fs, "db", m.manifest));
  const auto bytes = m.fs.content("db/" + m.name)->size();
  m.fs.overwrite("db/" + m.name, m.groups[5].at, Bytes(bytes - m.groups[5].at));
  const SalvageReport report = m.salvage_all();
  CHECK(has_line(report, m.name, "the log ends before the group"));
  CHECK(has_line(report, kOlderRows));
}

TEST_CASE("the only log is missing") {
  LogMachine m;
  REQUIRE_OK(m.fs.remove("db/" + m.name));
  const SalvageReport report = m.salvage_all();
  CHECK(m.numbers().at(LogMachine::row_name(1)) == 1001);
  CHECK(has_line(report, m.name, "the file is missing"));
  CHECK(has_line(report, kOlderRows));
}

TEST_CASE("a torn end after a crash is reported, because nobody can tell it from damage") {
  SalvageMachine m;
  m.write({{"a", 1}});
  m.process_kill();
  const std::string name = m.files_like(".wal").at(0);
  const uint64_t size = m.fs.content("db/" + name)->size();
  m.fs.overwrite("db/" + name, size, bytes_of("the start of something"));
  const SalvageReport report = m.salvage_all();
  CHECK(m.numbers() == m.expected());
  CHECK(has_line(report, name + ": bytes " + std::to_string(size), "a crash has cut a write that was not confirmed"));
  CHECK(has_line(report, kOlderRows));  // it can also be damage, and then the newest requests are lost
}

TEST_CASE("the end of a log that an open has dropped is no problem, because the next log goes on after it") {
  SalvageMachine m;
  m.write({{"a", 1}});
  m.process_kill();
  const std::string name = m.files_like(".wal").at(0);
  m.fs.overwrite("db/" + name, m.fs.content("db/" + name)->size(), bytes_of("the start of something"));
  const Bytes torn = *m.fs.content("db/" + name);
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().recovery.dropped_file == name);
  m.write({{"b", 2}});
  m.close();
  // As if the disk had refused to delete the old log.
  REQUIRE_FALSE(m.fs.content("db/" + name).has_value());
  REQUIRE_OK(must(m.fs.create("db/" + name))->write_at(0, torn));
  REQUIRE_OK(m.fs.remove("db/MANIFEST"));  // with it, salvage does not read this log
  const SalvageReport report = m.salvage_all();
  CHECK(m.numbers() == m.expected());
  CHECK_MESSAGE(!has_line(report, name), all_lines(report));
}

TEST_CASE("an empty log of a newer program, and a log with wrong request numbers: an open refuses, and the report says why") {
  LogMachine m;
  const wal::Identity identity{m.manifest.database_id, m.manifest.secret};
  const auto last = must(wal::find_remains(*must(m.fs.open_read("db/" + m.name)), m.manifest.oldest_log, identity)).groups.back();
  const uint64_t next_group = last.header.group + 1;
  const uint64_t next_seq = last.header.first_seq + last.header.count;
  SUBCASE("a newer program") {
    must(wal::LogWriter::create(m.fs, "db", identity, 90, 1'000'000'000, next_group));
    Bytes header = *m.fs.content("db/00000090.wal");
    header.resize(kBlockSize);
    header[8] = 2;  // the format version
    const uint32_t checksum = crc32c(ByteSpan(header).first(kBlockSize - 4));
    std::memcpy(header.data() + kBlockSize - 4, &checksum, sizeof checksum);
    m.fs.overwrite("db/00000090.wal", 0, header);
    CHECK_CODE(open_copy(m.disk()), Code::kDamaged);
    const SalvageReport report = m.salvage_all();
    CHECK_MESSAGE(has_line(report, "00000090.wal", "format version 2"), all_lines(report));
  }
  SUBCASE("a header that a crash has cut is no problem") {
    REQUIRE_OK(must(m.fs.create("db/00000090.wal"))->write_at(0, Bytes(100, 1)));
    REQUIRE_OK(open_copy(m.disk()));
    const SalvageReport report = m.salvage_all();
    CHECK(report.problems.empty());
    // A log that lost everything behind its header looks the same.
    REQUIRE(report.notes.size() == 1);
    CHECK(report.notes[0] == "00000090.wal: this log cannot be read. Requests after seq " + std::to_string(next_seq - 1) + " are lost if it had any");
  }
  SUBCASE("wrong request numbers") {
    auto log = must(wal::LogWriter::create(m.fs, "db", identity, 90, 1'000'000'000, next_group));
    ByteWriter payload;
    write_request(payload, DeleteRows{1, {SalvageMachine::row_name(9)}});
    must(log.append(1, next_seq + 3, 1, payload.span()));
    REQUIRE_OK(log.sync());
    CHECK_CODE(open_copy(m.disk()), Code::kDamaged);
    const SalvageReport report = m.salvage_all();
    CHECK_MESSAGE(has_line(report, "00000090.wal", "starts with request " + std::to_string(next_seq + 3) + ", expected " + std::to_string(next_seq)), all_lines(report));
  }
  CHECK(m.numbers().at(SalvageMachine::row_name(5)) == 3005);
}

TEST_CASE("a log that ends in its header: the report does not say that nothing is lost") {
  for (const uint64_t size : {uint64_t{16}, kBlockSize}) {
    CAPTURE(size);
    LogMachine m;
    Bytes bytes = *m.fs.content("db/" + m.name);
    bytes.resize(size);
    bytes[10] ^= 1;
    REQUIRE_OK(m.fs.remove("db/" + m.name));
    REQUIRE_OK(must(m.fs.create("db/" + m.name))->write_at(0, bytes));
    const SalvageReport report = m.salvage_all();
    CHECK_MESSAGE(has_line(report, m.name, "this log cannot be read. Requests after seq " + std::to_string(m.manifest.flushed_seq) + " are lost if it had any"), all_lines(report));
    CHECK_FALSE(has_line(report, m.name, "Nothing is lost"));
    CHECK(has_line(report, kOlderRows));
  }
}

TEST_CASE("a text that holds a copy of the log does not come back as requests") {
  // The bytes 0 and 0xFF are not possible in a text. So the copy is in the logs as it can be: a
  // forged group made of ASCII and zeros. The proofs are tested in wal_remains_test.cpp.
  LogMachine good;
  const Bytes log = *good.fs.content("db/" + good.name);
  SalvageMachine m;
  std::string text;
  for (const uint8_t byte : log) text.push_back(static_cast<char>(byte & 0x7F));
  must(m.db->put("docs", {{"copy", {}, {{"body", text}}, {}}}));
  m.versions["copy"].push_back({"copy", {}, {{"body", text}}, {}});
  m.write({{"b", 2}});
  m.close();
  const std::string name = m.files_like(".wal").at(0);
  m.fs.overwrite("db/" + name, kBlockSize * 2, Bytes(64));  // the header of the group with the copy
  m.salvage_all();
  CHECK(m.numbers() == std::map<std::string, int>{{"b", 2}});
}

TEST_CASE("rows of a collection whose schema is lost are reported") {
  SalvageMachine m;
  must(m.db->flush());
  must(m.db->create_collection(docs_spec("second")));
  must(m.db->put("second", {numbered_row("x", 1), numbered_row("y", 2)}));
  SchemaChange change;
  change.add_text = "title";
  must(m.db->change_schema("docs", change));
  must(m.db->put("docs", {{"a", {{"v", {1, 1}}}, {{"title", "t"}}, {{"n", value(1)}}}}));
  m.versions["a"].push_back({"a", {{"v", {1, 1}}}, {}, {{"n", value(1)}}});
  m.close();
  const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  const std::string name = wal::log_name(manifest.oldest_log);
  const auto groups = must(wal::find_remains(*must(m.fs.open_read("db/" + name)), manifest.oldest_log, {manifest.database_id, manifest.secret})).groups;
  m.fs.overwrite("db/" + name, groups.at(0).at, Bytes(64));
  m.fs.overwrite("db/" + name, groups.at(2).at, Bytes(64));
  const SalvageReport report = m.salvage_all();
  CHECK(has_line(report, name, "the schema of a collection is lost, so nobody knows its name and its fields. Lost: 2 rows"));
  CHECK(has_line(report, name, "the change that added a field is lost, so nobody knows its name. Lost: 1 value"));
  CHECK(m.numbers() == std::map<std::string, int>{{"a", 1}});
}

namespace {

// A disk on which the blocks from `begin` to `end` of every file cannot be read.
class BadBlocks final : public ReadOnlyFs {
 public:
  BadBlocks(Fs& disk, uint64_t begin, uint64_t end) : ReadOnlyFs(disk), begin_(begin), end_(end) {}
  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    VW_ASSIGN(auto file, disk_.open_read(path));
    return std::unique_ptr<File>(std::make_unique<BadFile>(std::move(file), *this));
  }
  uint64_t failed = 0;

 private:
  struct BadFile final : ReadOnlyFile {
    BadFile(std::unique_ptr<File> file, BadBlocks& disk) : ReadOnlyFile(std::move(file)), disk(disk) {}
    Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
      if (offset >= disk.end_ || offset + out.size() <= disk.begin_) return file_->read_at(offset, out);
      ++disk.failed;
      return Status(Code::kIoError, "a bad block");
    }
    BadBlocks& disk;
  };
  const uint64_t begin_;
  const uint64_t end_;
};

}  // namespace

TEST_CASE("one bad block costs only what is in it, and many of them do not cost endless time") {
  LogMachine m;
  BadBlocks disk(m.fs, m.groups[2].at, m.groups[2].at + kBlockSize);
  SalvageFs fs(disk);
  const auto file = must(fs.open_read("db/" + m.name));
  const auto found = must(wal::find_remains(*file, m.manifest.oldest_log, {m.manifest.database_id, m.manifest.secret}));
  std::vector<uint64_t> numbers;
  for (const wal::FoundGroup& group : found.groups) {
    if (group.header.count > 0) numbers.push_back(group.header.group);
  }
  const uint64_t first = m.groups[0].header.group;
  CHECK(numbers == std::vector<uint64_t>{first, first + 1, first + 3, first + 4, first + 5});

  // The read of this part does not start at the border of a block. Still, only the bad block is lost.
  const uint64_t start = m.groups[2].at - 100;
  Bytes found_bytes(kBlockSize + 200);
  CHECK(must(file->read_at(start, found_bytes)) == found_bytes.size());
  const Bytes stored = *m.fs.content("db/" + m.name);
  Bytes expected(stored.begin() + static_cast<std::ptrdiff_t>(start), stored.begin() + static_cast<std::ptrdiff_t>(start + found_bytes.size()));
  std::fill_n(expected.begin() + 100, kBlockSize, uint8_t{0});
  CHECK(found_bytes == expected);

  Bytes large(uint64_t{40} << 20, 1);
  REQUIRE_OK(must(m.fs.create("large"))->write_at(0, large));
  BadBlocks bad(m.fs, 0, large.size());
  const auto bad_file = must(SalvageFs(bad).open_read("large"));
  Bytes piece(uint64_t{1} << 20);
  for (uint64_t at = 0; at < large.size(); at += piece.size()) {
    CHECK(must(bad_file->read_at(at, piece)) == piece.size());
    CHECK(std::ranges::all_of(piece, [](uint8_t byte) { return byte == 0; }));
  }
  CHECK(bad.failed < 1100);
}

}  // namespace vw::test
