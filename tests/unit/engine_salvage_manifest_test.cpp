// salvage() without a usable manifest: the segments say themselves what they hold, and the secret of
// the logs comes from their headers.
#include <algorithm>

#include "base/plant.h"
#include "engine/segment_sections.h"
#include "engine_test_random.h"
#include "engine_test_salvage.h"
#include "store/segment_format.h"

namespace vw::test {
namespace {

const std::string kManifestPath = "db/MANIFEST";

// A database with the history of fill(), closed, and with something wrong in its folder.
struct Broken : SalvageMachine {
  std::string spec;
  Broken() {
    fill();
    spec = describe(db->stats().collections.at("docs").spec);
    close();
  }
  void damage_header(const std::string& file) { REQUIRE(fs.flip_bit("db/" + file, 100 * 8)); }
};

// Every live row is there with its last value. Rows that were deleted can be back, but only those.
void check_all_live(const SalvageMachine& m) {
  const auto found = m.numbers();
  for (const auto& [id, n] : m.expected()) {
    CAPTURE(id);
    REQUIRE(found.contains(id));
    CHECK(found.at(id) == n);
  }
}

}  // namespace

TEST_CASE("the manifest is gone, cut, zeroed or damaged: all live rows come back, and the report warns") {
  const std::vector<std::pair<std::string, std::function<void(Broken&)>>> faults = {
      {"it is missing", [](Broken& m) { REQUIRE_OK(m.fs.remove(kManifestPath)); }},
      {"it cannot be used", [](Broken& m) {
         const Bytes bytes = *m.fs.content(kManifestPath);
         REQUIRE_OK(m.fs.remove(kManifestPath));
         REQUIRE_OK(must(m.fs.create(kManifestPath))->write_at(0, ByteSpan(bytes).first(bytes.size() / 2)));
       }},
      {"it cannot be used", [](Broken& m) { m.fs.overwrite(kManifestPath, 0, Bytes(m.fs.content(kManifestPath)->size())); }},
      {"it cannot be used", [](Broken& m) { REQUIRE(m.fs.flip_bit(kManifestPath, 4200 * 8)); }},
      {"it cannot be used", [](Broken& m) { m.fs.set_unreadable(kManifestPath, true); }},
  };
  for (const auto& [text, fault] : faults) {
    Broken m;
    fault(m);
    const SalvageReport report = m.salvage_all();
    CHECK(report.problems.at(0).starts_with("MANIFEST: " + text));
    CHECK(report.problems.at(0).find("deleted rows can be back") != std::string::npos);
    CHECK(report.problems.back().starts_with(kOlderRows));
    CHECK_MESSAGE(report.problems.size() == 2, all_lines(report));
    check_all_live(m);
    // The deletes of these rows are in the log that is gone since the flush.
    CHECK(m.numbers().contains(Broken::row_name(3)));
    // The deletes of these are still in the log.
    CHECK_FALSE(m.numbers().contains(Broken::row_name(6)));
    CHECK_FALSE(m.numbers().contains("second"));
    CHECK(m.parts_missing == 0);
    CHECK(describe(m.saved->stats().collections.at("docs").spec) == m.spec);
  }
}

TEST_CASE("without a manifest, the secret comes from any log header that is left") {
  // Two logs with requests: the options of this machine start a new log with each put.
  const auto prepare = [](SalvageMachine& m) {
    m.write({{"a", 1}});
    must(m.db->flush());
    m.options.flush_bytes = 1;
    REQUIRE_OK(m.open());
    m.write({{"b", 2}});
    m.write({{"c", 3}});
    m.close();
    REQUIRE(m.files_like(".wal").size() >= 2);
    REQUIRE_OK(m.fs.remove(kManifestPath));
  };
  SUBCASE("one header is damaged") {
    SalvageMachine m;
    prepare(m);
    const std::string log = m.files_like(".wal").at(0);
    REQUIRE(m.fs.flip_bit("db/" + log, 100 * 8));
    const SalvageReport report = m.salvage_all();
    CHECK(m.numbers() == m.expected());
    CHECK(has_line(report, log, "(the header) are damaged. Nothing is lost by that"));
  }
  SUBCASE("all headers are damaged: only the segments are left") {
    SalvageMachine m;
    prepare(m);
    for (const std::string& log : m.files_like(".wal")) REQUIRE(m.fs.flip_bit("db/" + log, 100 * 8));
    const SalvageReport report = m.salvage_all();
    CHECK(m.numbers() == std::map<std::string, int>{{"a", 1}});
    for (const std::string& log : m.files_like(".wal")) CHECK(has_line(report, log, "the secret of the database is lost"));
    CHECK(has_line(report, "", "can be the start of a group, but nobody can prove it"));
    CHECK(has_line(report, kOlderRows));
  }
}

TEST_CASE("a log with its own secret, and a file of another database") {
  Broken m;
  // Another database with the same file numbers. Its files must not mix with ours.
  SalvageMachine other(2);
  other.write({{"foreign", 7}});
  must(other.db->flush());
  other.write({{"foreign", 8}});
  other.close();
  REQUIRE_OK(m.fs.remove(kManifestPath));
  const auto copy_in = [&](const std::string& from, const std::string& name) {
    REQUIRE_OK(must(m.fs.create("db/" + name))->write_at(0, *other.fs.content("db/" + from)));
  };
  copy_in(other.files_like(".seg").at(0), "00000900.seg");
  copy_in(other.files_like(".wal").at(0), "00000901.wal");
  // A log of our database that was written with another secret: a request for "row 7".
  const Bytes own = *m.fs.content("db/" + m.files_like(".wal").at(0));
  wal::Identity identity{};
  std::copy_n(own.begin() + 24, 16, identity.database_id.begin());
  identity.secret.fill(77);
  auto log = must(wal::LogWriter::create(m.fs, "db", identity, 950, 1'000'000'000, 100'000));
  StoredRow row{"row 7", {{1, {7007, 1}}}, {{2, "word7007 all"}}, {}};
  ByteWriter metadata;
  filter::write_object(metadata, {{"n", value(7007)}});
  row.metadata = metadata.take();
  ByteWriter payload;
  write_request(payload, PutRows{1, {row}});
  must(log.append(1, 100'000, 1, payload.span()));
  REQUIRE_OK(log.sync());
  m.versions["row 7"].push_back(numbered_row("row 7", 7007));

  const SalvageReport report = m.salvage_all();
  check_all_live(m);
  CHECK(m.numbers().at("row 7") == 7007);
  CHECK_FALSE(m.numbers().contains("foreign"));
  CHECK(has_line(report, "00000900.seg", "the file cannot be used"));
  CHECK(has_line(report, "00000901.wal", "it belongs to another database"));
}

TEST_CASE("two segments with the same id: the one with the newer requests wins, whatever its number is") {
  // After a merge of old segments, the higher file number can hold the older rows.
  Machine m;
  REQUIRE_OK(m.fs.create_folder("db"));
  const auto write = [&](uint64_t number, uint64_t seq, const std::string& word) {
    Memtable table(kKey);
    set_metrics(table, test_schema());
    table.add(prepared({"same", {}, {{3, word}}, {}}), seq);
    table.add(prepared({word, {}, {{3, word}}, {}}), seq);
    ThreadPool pool(0);
    write_content(m.fs, number, 5, must(build_content(test_schema(), {{&table, {0, 1}}}, kKey, pool)));
  };
  write(8, 20, "newer");
  write(9, 10, "older");
  const SalvageReport report = must(salvage(m.env, "db", "new"));
  CHECK(report.rows == 3);
  const auto copy = must(Database::open(m.env, "new", manual_options()));
  CHECK(must(copy->get("docs", {"same"}, kAll)).rows.at(0).texts.at("body") == "newer");
}

TEST_CASE("without a manifest, a segment that does not say what it holds is lost") {
  Broken m;
  const std::string name = m.files_like(".seg").at(0);
  const auto reader = must(store::ContainerReader::open(must(m.fs.open_read("db/" + name)),
                                                        {store::FileKind::kSegment, must(store::read_manifest(m.fs, "db")).database_id, store::parse_name(name).number}));
  const uint64_t at = must(reader.position_of(vw::store::format::kExtra + sections::kOrigin));
  REQUIRE(m.fs.flip_bit("db/" + name, at * 8));
  REQUIRE_OK(m.fs.remove(kManifestPath));
  const SalvageReport report = m.salvage_all();
  CHECK(has_line(report, name, "Lost: 60 rows"));
  CHECK_FALSE(m.numbers().contains(Broken::row_name(20)));
  CHECK(m.numbers().at(Broken::row_name(1)) == 3001);  // the log has it
}

TEST_CASE("a dropped collection does not come back, and a name goes to the newer collection") {
  for (const bool drop_is_lost : {false, true}) {
    CAPTURE(drop_is_lost);
    SalvageMachine m;
    m.write({{"old", 1}});
    must(m.db->flush());
    const std::string old_segment = "db/" + m.files_like(".seg").at(0);
    const Bytes old_bytes = *m.fs.content(old_segment);
    must(m.db->drop_collection("docs"));
    if (drop_is_lost) must(m.db->flush());  // now only the segment of the new collection says it
    must(m.db->create_collection(docs_spec()));
    m.live.clear();
    m.write({{"new", 2}});
    must(m.db->flush());
    m.close();
    // The flush has deleted the old segment. A refused delete would leave it.
    if (!m.fs.content(old_segment)) REQUIRE_OK(must(m.fs.create(old_segment))->write_at(0, old_bytes));
    REQUIRE_OK(m.fs.remove(kManifestPath));
    m.salvage_all();
    CHECK(m.numbers() == std::map<std::string, int>{{"new", 2}});
  }
}

TEST_CASE("without a manifest, a segment stands before the first request that is newer than its rows") {
  for (const bool deleted : {false, true}) {
    CAPTURE(deleted);
    SalvageMachine m;
    m.write({{"x", 1}, {"y", 1}});
    must(m.db->flush());
    if (deleted) m.erase({"x"});  // the request directly after the newest one of the segment
    else m.write({{"x", 2}});
    m.close();
    REQUIRE_OK(m.fs.remove(kManifestPath));
    static_cast<void>(m.salvage_all());
    CHECK(m.numbers() == m.expected());
  }
}

TEST_CASE("an old manifest over a newer database: a note names each segment that it does not know") {
  SalvageMachine m;
  m.write({{"a", 1}, {"b", 2}});
  must(m.db->flush());
  REQUIRE_OK(m.db->backup("old"));
  for (int i = 0; i < 9; ++i) m.write({{SalvageMachine::row_name(i), i}});
  must(m.db->flush());
  const uint64_t seq = m.db->stats().seq;
  const std::string newest = m.files_like(".seg").back();
  m.close();
  // With the newest log, salvage sees a gap in the groups. Without it, only the segment is left.
  for (const std::string& name : m.files_like(".wal")) REQUIRE_OK(m.fs.remove("db/" + name));
  for (const std::string& name : must(m.fs.list("old"))) {
    if (m.fs.content("db/" + name).has_value()) REQUIRE_OK(m.fs.remove("db/" + name));
    REQUIRE_OK(must(m.fs.create("db/" + name))->write_at(0, *m.fs.content("old/" + name)));
  }
  REQUIRE_OK(must(m.fs.create("db/00000090.seg"))->write_at(0, Bytes(100)));  // a crash has stopped its creation
  const SalvageReport report = m.salvage_all();
  CHECK(m.numbers() == std::map<std::string, int>{{"a", 1}, {"b", 2}});
  CHECK_MESSAGE(report.problems.empty(), all_lines(report));  // a crash leaves such files too
  const std::string start = "MANIFEST does not name this segment, so it was not used. ";
  CHECK_MESSAGE(has_line_in(report.notes, newest + ": " + start + "It has 9 rows, and its newest request has seq " + std::to_string(seq) + ". "),
                all_lines(report));
  CHECK_MESSAGE(has_line_in(report.notes, "00000090.seg: " + start + "It cannot be read: "), all_lines(report));
}

TEST_CASE("files of two databases and no manifest: a note says which database was taken") {
  Broken m;
  SalvageMachine second(2);  // another seed, so another database
  second.fill();
  second.close();
  const std::string segment = second.files_like(".seg").at(0);
  const Bytes bytes = *second.fs.content("db/" + segment);
  REQUIRE_OK(must(m.fs.create("db/00000090.seg"))->write_at(0, bytes));
  REQUIRE_OK(m.fs.remove(kManifestPath));
  const auto files = m.files_like(".seg").size() - 1 + m.files_like(".wal").size();
  const SalvageReport report = m.salvage_all();
  check_all_live(m);
  CHECK_MESSAGE(has_line_in(report.notes, "The folder: it holds files of 2 databases. The one with the most files was taken: " + std::to_string(files) +
                                              " files, for example " + m.files_like(".seg").at(0) + ". Left out: 1 file"),
                all_lines(report));
  CHECK_MESSAGE(has_line(report, "00000090.seg"), all_lines(report));  // its rows are not in the new database
}

}  // namespace vw::test
