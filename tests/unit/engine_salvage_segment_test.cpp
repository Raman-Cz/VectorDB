// salvage() with damaged segments: a row stays without the part that is damaged, and the report says
// what was lost and where.
#include <algorithm>
#include <limits>

#include "base/plant.h"
#include "build_kind.h"
#include "engine/segment_sections.h"
#include "engine_test_random.h"
#include "engine_test_salvage.h"
#include "store/segment_format.h"

namespace vw::test {
namespace {

// One large segment with some deleted rows, closed.
struct LargeSegment : SalvageMachine {
  explicit LargeSegment(int count = kFastBuild ? 30'000 : 6'000) : rows(count) {
    std::vector<std::pair<std::string, int>> all;
    for (int i = 0; i < count; ++i) all.emplace_back(SalvageMachine::row_name(i), i);
    for (size_t i = 0; i < all.size(); i += 10'000) write({all.begin() + static_cast<std::ptrdiff_t>(i), all.begin() + static_cast<std::ptrdiff_t>(std::min(all.size(), i + 10'000))});
    must(db->flush());
    erase({SalvageMachine::row_name(7), SalvageMachine::row_name(8)});
    must(db->flush());
    close();
    file = files_like(".seg").at(0);
    path = "db/" + file;
    database = must(store::read_manifest(fs, "db")).database_id;
  }
  store::ContainerReader reader() {
    return must(store::ContainerReader::open(must(fs.open_read(path)), {store::FileKind::kSegment, database, store::parse_name(file).number}));
  }
  // Damages one byte in the middle of a section.
  void damage(const std::string& section) {
    const store::ContainerReader container = reader();
    if (!places.contains(section)) places[section] = must(container.position_of(section)) + must(container.length(section)) / 2;
    REQUIRE(fs.flip_bit(path, places.at(section) * 8));
  }
  int rows;
  std::string file;
  std::string path;
  store::Id16 database{};
  std::map<std::string, uint64_t> places;  // of the damaged bytes
};

}  // namespace

TEST_CASE("each section that is damaged alone: the rows stay, without the damaged parts") {
  const std::vector<std::pair<std::string, std::string>> sections = {
      {"ids.starts", " rows"},           {"ids.bytes", " rows"},
      {"metadata.starts", "the metadata of "}, {"metadata.bytes", "the metadata of "},
      {"text.2.starts", "the text body of "},  {"text.2.bytes", "the text body of "},
      {"vectors.1.data", "the vector v of "},
  };
  LargeSegment m;
  for (const auto& [section, lost] : sections) {
    // With fewer rows, a chunk of the other sections holds a part of the next section too.
    if (!kFastBuild && section != "text.2.bytes") continue;
    CAPTURE(section);
    m.damage(section);
    const SalvageReport report = m.salvage_all("new " + section);
    CHECK_MESSAGE(report.problems.size() == 1, all_lines(report));
    CHECK(has_line(report, m.file + ": bytes ", section));
    CHECK(has_line(report, m.file, lost));
    const uint64_t rows_lost = static_cast<uint64_t>(m.rows) - 2 - report.rows;
    if (section.starts_with("ids")) {
      CHECK(rows_lost > 1000);
      CHECK(m.parts_missing == 0);
      CHECK(has_line(report, m.file, "Lost: " + std::to_string(rows_lost) + " rows"));
    } else {
      CHECK(rows_lost == 0);
      CHECK(m.parts_missing > 1000);
      CHECK(has_line(report, m.file, lost + std::to_string(m.parts_missing) + " rows"));
    }
    CHECK_FALSE(m.numbers().contains(LargeSegment::row_name(7)));
    m.damage(section);  // the same bit again: the file is good
  }
}

TEST_CASE("damage in an index, in the header or in the footer loses nothing") {
  // One checksum covers 64 KiB of the file, whatever is in there. Only in a large index is the damaged
  // block free of the data of the rows.
  LargeSegment m(kFastBuild ? 30'000 : 24'000);
  for (const std::string where : {"index", "header", "footer"}) {
    CAPTURE(where);
    const uint64_t size = m.fs.content(m.path)->size();
    const std::string index = vw::store::format::kExtra + sections::words(2);
    REQUIRE(must(m.reader().length(index)) > 2 * vw::store::kChunkSize);
    const auto flip = [&] {
      if (where == "index") m.damage(index);
      if (where == "header") REQUIRE(m.fs.flip_bit(m.path, 100 * 8));
      if (where == "footer") REQUIRE(m.fs.flip_bit(m.path, (size - 28) * 8));  // the position in the tail
    };
    flip();
    const SalvageReport report = m.salvage_all("new " + where);
    flip();
    CHECK(report.rows == static_cast<uint64_t>(m.rows) - 2);
    CHECK(m.parts_missing == 0);
    CHECK_MESSAGE(report.problems.size() == 1, all_lines(report));
    CHECK(has_line(report, m.file));
    CHECK(has_line(report, m.file, where == "footer" ? "the footer" : "Nothing is lost by that"));
  }
}

TEST_CASE("a segment that is missing or cut costs its live rows, and the rest comes back") {
  for (const bool cut : {false, true}) {
    SalvageMachine m;
    m.fill();
    m.close();
    const std::string file = m.files_like(".seg").at(0);
    const Bytes bytes = *m.fs.content("db/" + file);
    REQUIRE_OK(m.fs.remove("db/" + file));
    if (cut) REQUIRE_OK(must(m.fs.create("db/" + file))->write_at(0, ByteSpan(bytes).first(bytes.size() / 2)));
    const SalvageReport report = m.salvage_all();
    CHECK(has_line(report, file, cut ? "the file cannot be used" : "the file is missing"));
    CHECK(has_line(report, file, "Lost: 56 rows"));  // four of 60 were replaced or deleted before the last flush
    CHECK(m.numbers().at(SalvageMachine::row_name(1)) == 3001);
    CHECK(m.numbers().at("logged 1") == 2101);
    CHECK_FALSE(m.numbers().contains(SalvageMachine::row_name(20)));
  }
}

TEST_CASE("a damaged file of a dropped collection is reported, although no row is lost") {
  // The open refuses the folder because of this file, and the user must learn why.
  const std::vector<std::pair<std::string, std::function<void(SalvageMachine&, const std::string&)>>> faults = {
      {"are damaged. Nothing is lost by that: it held only the dropped collection gone",
       [](SalvageMachine& m, const std::string& path) { REQUIRE(m.fs.flip_bit(path, 5000 * 8)); }},
      {"(the header) are damaged. Nothing is lost by that",
       [](SalvageMachine& m, const std::string& path) { REQUIRE(m.fs.flip_bit(path, 100 * 8)); }},
      {"the file is missing. Nothing is lost by that: it held only the dropped collection gone",
       [](SalvageMachine& m, const std::string& path) { REQUIRE_OK(m.fs.remove(path)); }},
      {"the file cannot be used: the file has only 9 bytes. Nothing is lost by that: it held only the dropped collection gone",
       [](SalvageMachine& m, const std::string& path) {
         REQUIRE_OK(m.fs.remove(path));
         REQUIRE_OK(must(m.fs.create(path))->write_at(0, bytes_of("too short")));
       }},
  };
  for (const auto& [text, fault] : faults) {
    CAPTURE(text);
    SalvageMachine m;
    m.fill();
    m.add_dropped_collection();
    m.close();
    const std::string file = m.files_like(".seg").back();
    fault(m, "db/" + file);
    CHECK_CODE(open_copy(m.disk()), Code::kDamaged);
    const SalvageReport report = m.salvage_all();
    CHECK_MESSAGE(report.problems.size() == 1, all_lines(report));
    CHECK_MESSAGE(has_line(report, file, text), all_lines(report));
    CHECK(m.numbers() == m.expected());
    CHECK_FALSE(m.saved->stats().collections.contains("gone"));
  }
}

TEST_CASE("the manifest and a segment do not agree about the number of rows") {
  // Then the marks can belong to other rows, and a wrong one would give back a deleted row.
  SalvageMachine m;
  m.fill();
  m.close();
  store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  ++manifest.segments.at(0).row_count;
  ++manifest.generation;
  REQUIRE_OK(store::publish_manifest(m.fs, "db", manifest));
  const SalvageReport report = m.salvage_all();
  CHECK(has_line(report, "", "but the manifest expects 61. So nobody can tell which rows are deleted"));
  CHECK_FALSE(m.numbers().contains(SalvageMachine::row_name(20)));
}

TEST_CASE("a file that cannot be read at all does not stop the salvage") {
  SalvageMachine m;
  m.fill();
  m.close();
  const std::string file = m.files_like(".seg").at(0);
  m.fs.set_unreadable("db/" + file, true);
  const SalvageReport report = must(salvage(m.env, "db", "new"));
  CHECK(has_line(report, file, "the file cannot be used"));
  CHECK(report.rows == 7);
}

TEST_CASE("values that no database accepts are left out one by one, and the rest of the row stays") {
  // Right checksums, wrong content: only a fault of a program can write this.
  Machine m;
  REQUIRE_OK(m.fs.create_folder("db"));
  Memtable table(kKey);
  set_metrics(table, test_schema());
  for (const std::string id : {"good", "vector", "text", "both"}) {
    table.add(prepared({id, {{1, {1, 0, 0, 0}}, {2, {1, 2}}}, {{3, "red"}}, {{"year", value(1)}}}), 1);
  }
  ThreadPool pool(0);
  store::SegmentContent content = must(build_content(test_schema(), {{&table, {0, 1, 2, 3}}}, kKey, pool));
  content.vectors.at(1).data[4] = std::numeric_limits<float>::quiet_NaN();
  content.vectors.at(1).data[12] = std::numeric_limits<float>::infinity();
  content.texts.at(3)[2] = "\xFF\xFE";
  content.texts.at(3)[3] = "\xFF\xFE";
  write_content(m.fs, 3, 5, content);
  const SalvageReport report = must(salvage(m.env, "db", "new"));
  CHECK(report.rows == 4);
  uint64_t refused = 0;
  for (const std::string& line : report.problems) refused += line.starts_with("00000003.seg: the database refuses a value: ") ? 1 : 0;
  CHECK_MESSAGE(refused == 4, all_lines(report));
  const auto copy = must(Database::open(m.env, "new", manual_options()));
  for (const Row& row : must(copy->get("docs", {"good", "vector", "text", "both"}, kAll)).rows) {
    CAPTURE(row.id);
    CHECK(row.vectors.contains("v1") == (row.id == "good" || row.id == "text"));
    CHECK(row.texts.contains("body") == (row.id == "good" || row.id == "vector"));
    CHECK(row.vectors.at("v2") == std::vector<float>{1, 2});
    CHECK(row.metadata.size() == 1);
  }
}

TEST_CASE("a value that a declared field does not accept any more") {
  // Without the manifest, a deleted row comes back. It was written before the field was declared.
  SalvageMachine m;
  must(m.db->put("docs", {{"text", {}, {}, {{"year", value("last")}}}}));
  m.versions["text"].push_back({"text", {}, {}, {{"year", value("last")}}});
  must(m.db->flush());
  m.erase({"text"});
  SchemaChange change;
  change.add_field = IndexedFieldSpec{"year", filter::FieldType::kInt};
  must(m.db->change_schema("docs", change));
  must(m.db->put("docs", {{"number", {}, {}, {{"year", value(2020)}}}}));
  m.versions["number"].push_back({"number", {}, {}, {{"year", value(2020)}}});
  must(m.db->flush());
  m.close();
  REQUIRE_OK(m.fs.remove("db/MANIFEST"));
  const SalvageReport report = m.salvage_all();
  CHECK(m.rows().size() == 2);
  CHECK(has_line(report, "collection docs", "the metadata field year is not declared any more"));
  CHECK(m.saved->stats().collections.at("docs").spec.fields.size() == 1);
}

}  // namespace vw::test
