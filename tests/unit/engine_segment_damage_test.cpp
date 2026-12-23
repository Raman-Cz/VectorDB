// Files with right checksums and wrong content, as somebody could write them on purpose. A segment
// with a broken rule does not open. A segment that opens never makes a read leave its memory.
#include <algorithm>

#include "engine_test_random.h"
#include "store_test_files.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint32_t kRows = 40;

store::SegmentContent good_content(const store::Schema& schema) {
  Chooser choose(4);
  Memtable table(kKey);
  set_metrics(table, schema);
  Pick pick{&table, {}};
  for (uint32_t i = 0; i < kRows; ++i) {
    TestRow row = random_row(choose, schema, "row" + std::to_string(i));
    if (i == 0) row = {"row0", {{1, {1, 0, 0, 0}}, {2, {1, 2}}}, {{3, "red blue"}}, {{"tenant", value("a")}}};
    if (i == 1) row = {"row1", {{1, {1, 0, 0, 0}}}, {}, {}};
    pick.rows.push_back(table.add(prepared(row), 1));
  }
  ThreadPool pool(0);
  return must(build_content(schema, {pick}, kKey, pool));
}

struct Case {
  store::Schema schema = test_schema();
  store::SegmentContent content = good_content(schema);
  std::vector<uint32_t> marks;
  uint32_t more_rows = 0;  // what the manifest says too much
  uint64_t more_bytes = 0;

  std::shared_ptr<SimFs> disk = std::make_shared<SimFs>(1);  // the segment reads from it later
  uint64_t number = 3;

  Result<std::shared_ptr<Segment>> open() {
    REQUIRE_OK(disk->create_folder("db"));
    store::SegmentEntry entry = write_content(*disk, number++, schema.collection, content);
    entry.marks = marks;
    entry.row_count += more_rows;
    entry.bytes += more_bytes;
    return Segment::open(*disk, "db", kDatabase, entry, schema, kKey);
  }
};

Bytes metadata(const filter::Object& object) {
  ByteWriter out;
  filter::write_object(out, object);
  return out.take();
}
Bytes field_list(const std::vector<uint32_t>& vectors, const std::vector<uint32_t>& texts, const std::vector<uint32_t>& indexed) {
  ByteWriter out;
  out.put(uint8_t{1});
  for (const auto& list : {vectors, texts, indexed}) {
    out.put(uint64_t{list.size()});
    for (const uint32_t field : list) out.put(field);
  }
  return out.take();
}

// Every question that reads something of each section.
void ask_everything(const Segment& segment, const store::Schema& schema) {
  const Bitmap all = segment.visible_rows(1, segment.row_count());
  for (const auto& field : schema.vectors) {
    for (uint32_t row = 0; row < segment.row_count(); ++row) (void)segment.vector(field.id, row);
    std::vector<float> query(field.dim, 0.0F);
    query[0] = 1;
    VectorQuery q;
    q.field = field.id;
    q.vector = query;
    for (const uint32_t k : {1U, 1000U}) {
      q.k = k;
      const auto answer = segment.search_vector(q, all);
      REQUIRE(answer.ok());
      for (const VectorHit& hit : answer->hits) REQUIRE(hit.row < segment.row_count());
    }
  }
  for (const auto& field : schema.texts) {
    for (uint32_t row = 0; row < segment.row_count(); ++row) (void)segment.text(field.id, row).ok();
    if (const text::Source* words = segment.text_source(field.id)) {
      for (const char* word : {"red", "blue", "a"}) {
        words->visit(word, [&](const text::Posting& p) { REQUIRE(p.row < segment.row_count()); });
      }
    }
  }
  for (const auto& field : schema.fields) {
    const filter::FieldIndex* index = segment.field_index(field.id);
    if (index == nullptr) continue;
    filter::Filter filter{filter::Op::kNe, field.name, {value("a")}, {}};
    REQUIRE(index->find(filter).size() == segment.row_count());
  }
  (void)segment.check_all(schema).ok();
}

}  // namespace

TEST_CASE("a segment opens only if every value in it is allowed and fits schema and manifest") {
  REQUIRE_OK(Case().open().status());
  const float nan = std::nanf("");
  using Change = std::function<void(Case&)>;
  const std::vector<std::tuple<std::string, std::string, Change>> faults = {
      {"another row count", "but the manifest says", [](Case& c) { c.more_rows = 1; }},
      {"another size", "and the manifest says", [](Case& c) { c.more_bytes = 1; }},
      {"a mark of no row", "marks", [](Case& c) { c.marks = {1, kRows}; }},
      {"marks that fall", "marks", [](Case& c) { c.marks = {2, 1}; }},
      {"a mark twice", "marks", [](Case& c) { c.marks = {2, 2}; }},
      {"an empty id", "an id has", [](Case& c) { c.content.ids[7].clear(); }},
      {"a long id", "an id has", [](Case& c) { c.content.ids[7].assign(513, 'x'); }},
      {"a control character", "control", [](Case& c) { c.content.ids[7] = "a\nb"; }},
      {"an id with bad UTF-8", "UTF-8", [](Case& c) { c.content.ids[7] = "\xFF"; }},
      {"broken metadata", "metadata", [](Case& c) { c.content.metadata[7] = {1, 2, 3}; }},
      {"a declared field of another type", "another type", [](Case& c) { c.content.metadata[7] = metadata({{"year", value("x")}}); }},
      {"another dimension", "numbers", [](Case& c) { c.schema.vectors[0].dim = 2; }},
      {"an infinite number", "not finite", [&](Case& c) { c.content.vectors[2].data[1] = nan; }},
      {"a long vector", "longer than", [](Case& c) { c.content.vectors[2].data[1] = 1.1e18F; }},
      {"a cosine vector that is no unit vector", "length 1", [](Case& c) { c.content.vectors[1].data[0] = 1.001F; }},
      {"another metric", "codes", [](Case& c) { c.schema.vectors[1].metric = 2; }},
      {"an unknown metric", "metric", [](Case& c) { c.schema.vectors[1].metric = 4; }},
      {"no codes", "codes.2", [](Case& c) { c.content.extra.erase("codes.2"); }},
      {"codes of another field", "codes", [](Case& c) { c.content.extra["codes.2"] = c.content.extra["codes.1"]; }},
      {"no words", "words.3", [](Case& c) { c.content.extra.erase("words.3"); }},
      {"short words", "rows with a text", [](Case& c) { c.content.extra["words.3"].resize(3); }},
      {"a text that the list does not name", "does not fit the texts", [](Case& c) { c.content.extra["words.3"][0] = 0; }},
      {"words for a row without a text", "without a text", [](Case& c) {
         c.content.extra["words.3"][0] = 0;  // the first eight rows
         std::fill_n(c.content.texts[3].begin(), 8, std::nullopt);
       }},
      {"a text index of another type", "field index", [](Case& c) { c.schema.fields[0].type = 2; c.schema.fields[0].name = "other"; }},
      {"no field index", "index.5", [](Case& c) { c.content.extra.erase("index.5"); }},
      {"no field list", "fields", [](Case& c) { c.content.extra.erase("fields"); }},
      {"a field list of another version", "version", [](Case& c) { c.content.extra["fields"][0] = 2; }},
      {"a long field list", "length", [](Case& c) { c.content.extra["fields"].push_back(0); }},
      {"a field list that falls", "rise", [](Case& c) { c.content.extra["fields"] = field_list({2, 1}, {3, 4}, {5, 6}); }},
      {"a vector field that is not listed", "field list", [](Case& c) { c.content.extra["fields"] = field_list({1}, {3, 4}, {5, 6}); }},
      {"a text field that is not listed", "field list", [](Case& c) { c.content.extra["fields"] = field_list({1, 2}, {4}, {5, 6}); }},
  };
  for (const auto& [name, reason, change] : faults) {
    CAPTURE(name);
    Case broken;
    change(broken);
    const Status status = broken.open().status();
    CHECK_CODE(status, Code::kDamaged);
    CHECK_MESSAGE(status.message().find(reason) != std::string::npos, status.to_string());
  }
}

TEST_CASE("a marked row may break a type that was declared after its delete") {
  Case c;
  c.content.metadata[7] = metadata({{"year", value("not a number")}});
  CHECK_CODE(c.open().status(), Code::kDamaged);
  c.marks = {7};
  REQUIRE_OK(c.open().status());
}

TEST_CASE("a text that is not valid UTF-8 never leaves a segment") {
  Case c;
  c.content.texts[3][0] = "red\xFF blue";
  const auto segment = must(c.open());
  CHECK_CODE(segment->text(3, 0).status(), Code::kDamaged);
  ThreadPool pool(0);
  CHECK_CODE(build_content(c.schema, {{segment.get(), {0}}}, kKey, pool).status(), Code::kDamaged);
}

TEST_CASE("the full check finds index bytes that do not fit the rows") {
  Case good;
  const auto check = [](Case& c) { return must(c.open())->check_all(c.schema); };
  REQUIRE_OK(check(good));
  // The index bytes of a segment in which rows 2 and 3 have changed their places.
  Case swapped;
  std::swap(swapped.content.metadata[0], swapped.content.metadata[1]);
  CHECK_CODE(check(swapped), Code::kDamaged);
  Case text;
  text.content.texts[3][0] = "red green";
  CHECK_CODE(check(text), Code::kDamaged);
  Case codes;
  std::vector<float>& numbers = codes.content.vectors[2].data;
  std::reverse(numbers.begin(), numbers.end());
  CHECK_CODE(check(codes), Code::kDamaged);
}

TEST_CASE("random damage with right checksums gives an error or a segment that is safe to read") {
  const uint64_t seed = seed_or(1);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  const store::Schema schema = test_schema();
  SimFs source(1);
  REQUIRE_OK(source.create_folder("db"));
  const store::SegmentEntry entry = write_content(source, 3, schema.collection, good_content(schema));
  const FileIdentity identity{FileKind::kSegment, kDatabase, 3};
  const ContainerReader reader = must(ContainerReader::open(must(source.open_read("db/00000003.seg")), identity));
  uint32_t opened = 0;
  uint32_t refused = 0;
  for (const std::string& target : reader.names()) {
    for (int run = 0; run < 25; ++run) {
      Sections sections;
      for (const std::string& name : reader.names()) {
        sections.emplace_back(name, must(reader.read(name)));
        Bytes& bytes = sections.back().second;
        if (name != target || bytes.empty()) continue;
        for (uint64_t changes = 1 + random() % 3; changes > 0; --changes) {
          uint8_t& byte = bytes[random() % bytes.size()];
          byte = static_cast<uint8_t>(run % 2 == 0 ? byte ^ (1U << (random() % 8)) : random());
        }
        if (run % 10 == 9) bytes.resize(random() % (bytes.size() + 8));
      }
      SimFs fs(1);
      REQUIRE_OK(fs.create_folder("db"));
      REQUIRE_OK(write_container(fs, "db/00000003.seg", identity, sections));
      store::SegmentEntry changed = entry;
      changed.bytes = fs.content("db/00000003.seg")->size();
      const auto segment = Segment::open(fs, "db", kDatabase, changed, schema, kKey);
      if (!segment.ok()) {
        CHECK_CODE(segment.status(), Code::kDamaged);
        ++refused;
        continue;
      }
      ++opened;
      ask_everything(*segment.value(), schema);
    }
  }
  MESSAGE("opened ", opened, ", refused ", refused);
  CHECK(opened > 0);
  CHECK(refused > opened);
}
