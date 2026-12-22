// The section `origin` of a segment: the schema of its rows, and the newest request in it. Salvage
// needs both when the manifest is gone.
#include "base/plant.h"
#include "engine/segment_sections.h"
#include "engine_test_machine.h"
#include "engine_test_random.h"

namespace vw::test {
namespace {

using sections::Origin;

Origin origin_of(SimFs& fs, const store::SegmentEntry& entry, const store::Id16& database) {
  const auto file = must(store::SegmentReader::open(fs, "db", database, entry.number, kKey, entry.bytes));
  return must(Origin::read(must(file->extra(sections::kOrigin))));
}

// One row in a segment whose origin a test can change.
struct Case {
  store::Schema schema = test_schema();
  Origin origin{test_schema(), 1};
  bool with_origin = true;

  Status open() const {
    Memtable table(kKey);
    set_metrics(table, test_schema());
    table.add(prepared({"a", {{1, {1, 0, 0, 0}}}, {{3, "red"}}, {{"tenant", value("x")}}}), 1);
    ThreadPool pool(0);
    store::SegmentContent content = must(build_content(test_schema(), {{&table, {0}}}, kKey, pool));
    ByteWriter bytes;
    origin.write(bytes);
    content.extra[sections::kOrigin] = bytes.take();
    if (!with_origin) content.extra.erase(sections::kOrigin);
    SimFs fs(1);
    REQUIRE_OK(fs.create_folder("db"));
    const store::SegmentEntry entry = write_content(fs, 3, schema.collection, content);
    return Segment::open(fs, "db", kDatabase, entry, schema, kKey).status();
  }
};

}  // namespace

TEST_CASE("a segment holds the schema of its rows and the newest request in it") {
  DocsMachine m;
  m.put("a", 1);
  const uint64_t newest = m.put("b", 2).seq;
  m.remove("a");  // a later request, but it wrote no row
  must(m.db->flush());
  const store::Manifest manifest = must(store::read_manifest(m.fs, "db"));
  REQUIRE(manifest.segments.size() == 1);
  const Origin origin = origin_of(m.fs, manifest.segments[0], manifest.database_id);
  CHECK(origin.newest_seq == newest);
  CHECK(origin.schema == manifest.schemas.at(0));
}

TEST_CASE("an open refuses a segment whose origin does not fit the manifest") {
  REQUIRE_OK(Case().open());
  using Change = std::function<void(Case&)>;
  const std::vector<std::tuple<std::string, std::string, Change>> faults = {
      {"no origin", "origin", [](Case& c) { c.with_origin = false; }},
      {"another collection", "another collection", [](Case& c) { c.origin.schema.collection = 6; }},
      {"another name", "another collection", [](Case& c) { c.origin.schema.name = "other"; }},
      {"a field less", "different fields", [](Case& c) { c.origin.schema.texts.pop_back(); }},
      {"another field name", "another way", [](Case& c) { c.origin.schema.texts[0].name = "other"; }},
      {"another model", "another way", [](Case& c) { c.origin.schema.vectors[0].model = "other"; }},
      {"another type", "another way", [](Case& c) { c.origin.schema.fields[0].type = 2; }},
      {"a schema that is not valid", "", [](Case& c) { c.origin.schema.vectors[0].dim = 0; }},
  };
  for (const auto& [name, reason, change] : faults) {
    CAPTURE(name);
    Case broken;
    change(broken);
    const Status status = broken.open();
    CHECK_CODE(status, Code::kDamaged);
    CHECK_MESSAGE(status.message().find(reason) != std::string::npos, status.to_string());
  }
  // Fields can come and go after the segment was built.
  Case later;
  later.schema.version = 9;
  later.schema.texts.pop_back();
  later.schema.fields.pop_back();
  REQUIRE_OK(later.open());
}

TEST_CASE("the bytes of an origin have one form") {
  ByteWriter out;
  Origin{test_schema(), 77}.write(out);
  const Bytes good = out.take();
  CHECK(must(Origin::read(good)).newest_seq == 77);
  Bytes longer = good;
  longer.push_back(0);
  CHECK_CODE(Origin::read(longer).status(), Code::kDamaged);
  Bytes other_version = good;
  other_version[0] = 2;
  CHECK_CODE(Origin::read(other_version).status(), Code::kDamaged);
  for (size_t size = 0; size < good.size(); ++size) {
    CHECK_CODE(Origin::read(ByteSpan(good).first(size)).status(), Code::kDamaged);
  }
}

// Salvage without a manifest trusts this rule: marks are lost, so an id can be in many segments.
TEST_CASE("random histories: of two segments with one id, the higher newest seq has the newer version") {
  const uint64_t first = seed_or(1);
  uint64_t compared = 0;
  for (uint64_t seed = first; seed < first + 60; ++seed) {
    CAPTURE(seed);
    Chooser choose(seed);
    World world(test_schema());
    for (int step = 0; step < 80; ++step) {
      random_step(choose, world, 8);
      std::map<std::string, std::map<uint64_t, uint64_t>> versions;  // id: newest seq of the file, then seq of the row
      for (size_t i = 0; i < world.segments(); ++i) {
        const Segment& segment = world.segment(i);
        for (uint32_t row = 0; row < segment.row_count(); ++row) {
          // The row was written by the last version that existed when it was deleted, or by the live one.
          const uint64_t deleted = segment.deleted_seq(row);
          const Version* version = nullptr;
          for (const Version& v : world.reference.versions) {
            if (v.row.id == segment.id(row) && v.deleted == deleted) version = &v;
          }
          REQUIRE(version != nullptr);
          REQUIRE(version->seq <= segment.written_seq(row));
          auto& of_id = versions[std::string(segment.id(row))];
          REQUIRE(!of_id.contains(segment.written_seq(row)));
          of_id[segment.written_seq(row)] = version->seq;
        }
      }
      for (const auto& [id, by_file] : versions) {
        uint64_t last = 0;
        for (const auto& [newest, seq] : by_file) {
          compared += last > 0 ? 1 : 0;
          REQUIRE(seq > last);
          last = seq;
        }
      }
    }
  }
  CHECK(compared > 500);
}

}  // namespace vw::test
