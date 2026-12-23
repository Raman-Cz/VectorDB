// Target "segment": all sections of a segment file, and of its graph files, behind correct
// checksums. The schema is the one of fuzz_schema.h, sometimes with a change: a forged manifest can
// name a schema that does not fit to the file.
// - A segment that opens answers every question, and no row number is above the count.
// - A segment that also passes check_all() gives the same rows with and without its indexes.
// - Its rows can go into a new segment, as a merge does it.
// The sections "@params" and "@graph.<field>" are not in the segment file.
#include <cmath>
#include <cstdio>
#include <map>

#include "fuzz_chooser.h"
#include "fuzz_model.h"
#include "fuzz_schema.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

const std::string kFolder = "db";
constexpr uint64_t kSeq = 1;

Section take_section(Sections& sections, const std::string& name) {
  Section out{name, {}};
  if (const Section* found = find(sections, name)) out = *found;
  std::erase_if(sections, [&](const Section& section) { return section.name == name; });
  return out;
}

// Every value of the store alone. It has no promise about the values, only about the memory.
void read_store(const store::SegmentReader& reader) {
  for (uint32_t row = 0; row < reader.row_count(); ++row) {
    VW_CHECK(reader.find(reader.id(row)) == row);
    (void)reader.metadata(row);
    for (const uint32_t field : reader.text_fields()) VW_CHECK(reader.text(field, row).ok());
    for (const uint32_t field : {1U, 2U}) {
      const store::VectorColumn* column = reader.vectors(field);
      if (column == nullptr) continue;
      const auto slot = reader.slot_of(*column, row);
      if (slot) VW_CHECK((uint64_t{*slot} + 1) * column->dim <= column->data.size());
    }
  }
  VW_CHECK(reader.check_all().ok());  // the target wrote the checksums
}

struct Search {
  uint32_t k;
  uint32_t effort;
  bool exact;
};

VectorAnswer search(const Segment& segment, const store::VectorField& field, const Bitmap& allowed, const Search& how) {
  std::vector<float> numbers(field.dim, 0.25F);
  numbers[0] = 1;
  const auto vector = index::prepare_vector(numbers, field.dim, metric_of(field));
  VW_CHECK(vector.ok());
  const auto answer = segment.search_vector({field.id, vector.value(), how.k, how.effort, how.exact, {}}, allowed);
  VW_CHECK(answer.ok() && !answer->stopped && answer->hits.size() <= how.k);
  Bitmap seen(segment.row_count());
  const Bitmap with_vector = segment.with_vector(field.id, segment.row_count());
  for (const VectorHit& hit : answer->hits) {
    VW_CHECK(hit.row < segment.row_count() && allowed.test(hit.row) && with_vector.test(hit.row) && !seen.test(hit.row));
    VW_CHECK(std::isfinite(hit.score));
    seen.set(hit.row);
  }
  return answer.value();
}

void read_rows(const Segment& segment, const store::Schema& schema, const Bitmap& visible) {
  for (uint32_t row = 0; row < segment.row_count(); ++row) {
    VW_CHECK(segment.visible(row, kSeq) == visible.test(row));
    VW_CHECK(id_mistakes(std::string(segment.id(row))).none());
    VW_CHECK(segment.find(segment.id(row), kSeq) == (visible.test(row) ? std::optional(row) : std::nullopt));
    const auto metadata = filter::read_object(segment.metadata(row));
    VW_CHECK(metadata.ok());
    for (const store::IndexedField& field : schema.fields) {  // a deleted row may hold a value of an older type
      const auto value = metadata->find(field.name);
      const bool right = value == metadata->end() || rules::fits(static_cast<filter::FieldType>(field.type), value->second);
      VW_CHECK(right || !visible.test(row));
    }
    for (const store::VectorField& field : schema.vectors) {
      const size_t size = segment.vector(field.id, row).size();
      VW_CHECK(size == 0 || size == field.dim);
      VW_CHECK((size > 0) == segment.with_vector(field.id, segment.row_count()).test(row));
    }
    for (const store::TextField& field : schema.texts) {
      const auto text = segment.text(field.id, row);  // bad UTF-8 is an error only here
      VW_CHECK(text.ok() || text.status().code() == Code::kDamaged);
      if (text.ok() && text.value()) VW_CHECK(valid_utf8(*text.value()));
    }
  }
}

// The rows that check_all() accepted: each index says the same as the row.
void compare_indexes(const Segment& segment, const store::Schema& schema, Chooser& choose) {
  for (const store::IndexedField& field : schema.fields) {
    const filter::FieldIndex* index = segment.field_index(field.id);
    if (index == nullptr) continue;
    filter::Filter rule = choose.filter(20);
    rule.field = field.name;
    if (rule.op >= filter::Op::kAnd || !filter::check_filter(rule).ok()) continue;
    const Bitmap found = index->find(rule);
    for (uint32_t row = 0; row < segment.row_count(); ++row) {
      if (!segment.visible(row, kSeq)) continue;
      VW_CHECK(found.test(row) == filter::matches_stored(rule, segment.metadata(row)));
    }
  }
  for (const store::TextField& field : schema.texts) {
    const text::Source* source = segment.text_source(field.id);
    if (source == nullptr) continue;
    for (uint32_t row = 0; row < segment.row_count(); ++row) {
      const auto text = segment.text(field.id, row);
      VW_CHECK(text.ok() && text.value().has_value() == segment.has_text(field.id, row));
      if (!text.value()) continue;
      const text::Counted counted = text::count_words(*text.value());
      VW_CHECK(source->length_of(row) == counted.length);
      if (counted.words.empty()) continue;
      const text::WordCount& wanted = counted.words[choose.pick(256) % counted.words.size()];
      uint32_t count = 0;
      source->visit(wanted.word, [&](const text::Posting& p) { count += p.row == row ? p.count : 0; });
      VW_CHECK(count == wanted.count);
    }
  }
}

// What a merge does. The file can hold values that no longer fit, so an error is allowed.
void merge(const Segment& segment, const store::Schema& schema, const Bitmap& visible, bool is_checked) {
  Pick pick{&segment, {}};
  visible.for_each([&](uint32_t row) { pick.rows.push_back(row); });
  ThreadPool pool(0);
  const auto content = build_content(schema, {pick}, kKey, pool);
  // kInternal comes from the test helper: the joined word index does not fit the texts. A file that
  // check_all() refuses can hold such an index. After a good check, there is no excuse.
  const Code code = content.status().code();
  const bool as_promised = content.ok() || (!is_checked && (code == Code::kDamaged || code == Code::kInternal));
  if (!as_promised) {
    std::fprintf(stderr, "%s, checked: %d\n", content.status().to_string().c_str(), static_cast<int>(is_checked));
  }
  VW_CHECK(as_promised);
  if (content.ok()) VW_CHECK(content->ids.size() == pick.rows.size());
}

void use(const Segment& segment, const store::Schema& schema, Chooser& choose) {
  const Bitmap visible = segment.visible_rows(kSeq, segment.row_count());
  read_rows(segment, schema, visible);
  for (const store::VectorField& field : schema.vectors) {
    const Search how{static_cast<uint32_t>(choose.pick(60)), static_cast<uint32_t>(choose.pick(30)), false};
    (void)search(segment, field, visible, how);
    (void)search(segment, field, visible, {1, 1, false});  // the cheapest search uses a graph first
    const VectorAnswer exact = search(segment, field, visible, {segment.row_count(), 1, true});
    VW_CHECK(!exact.used_graph);
  }
  const bool is_checked = segment.check_all(schema).ok();
  if (is_checked) compare_indexes(segment, schema, choose);
  merge(segment, schema, visible, is_checked);
}

store::Schema chosen_schema(Chooser& choose) {
  store::Schema schema = fuzz_schema();
  switch (choose.pick(64)) {
    case 1: schema.vectors[0].dim = 2; break;
    case 2: schema.vectors[1].dim = 4; break;
    case 3: schema.vectors[0].metric = static_cast<uint8_t>(index::Metric::kDot); break;
    case 4: schema.vectors.pop_back(); break;                                   // dropped after the segment was written
    case 5: schema.vectors.push_back({9, "v3", 2, schema.vectors[1].metric, ""}); break;  // added after it
    case 6: schema.texts.push_back({9, "more"}); break;
    case 7: schema.fields.push_back({9, "open2", schema.fields[0].type}); break;
    case 8: std::swap(schema.fields[0].type, schema.fields[1].type); break;
    default: break;
  }
  schema.next_field_id = 10;
  return schema;
}

std::vector<uint32_t> marks(Chooser& choose, uint32_t row_count) {
  std::vector<uint32_t> rows;
  for (uint32_t row = static_cast<uint32_t>(choose.pick(64)); row < row_count && choose.more(); row += static_cast<uint32_t>(choose.pick(64))) {
    rows.push_back(row);  // a step of 0 gives the same row twice, which is an error
  }
  return rows;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Sections sections = unpack({data, size});
  const Section params = take_section(sections, "@params");
  Chooser choose(params.bytes);
  BytesFolder folder;
  std::map<uint32_t, Bytes> graphs;
  for (const store::VectorField& field : fuzz_schema().vectors) {
    const Section graph = take_section(sections, "@graph." + std::to_string(field.id));
    const uint64_t number = kGraphNumber + field.id;
    folder.add(store::file_name(store::FileKind::kGraph, number),
               container_bytes({{"graph", graph.bytes}}, {store::FileKind::kGraph, kDatabase, number}));
    graphs[field.id] = graph.bytes;
  }
  Bytes file = container_bytes(sections, {store::FileKind::kSegment, kDatabase, kSegmentNumber});
  const uint64_t file_size = file.size();
  folder.add(store::file_name(store::FileKind::kSegment, kSegmentNumber), std::move(file));

  const auto reader = store::SegmentReader::open(folder, kFolder, kDatabase, kSegmentNumber, kKey, std::nullopt);
  if (!reader.ok()) {
    VW_CHECK(reader.status().code() == Code::kDamaged);
    return 0;
  }
  read_store(*reader.value());

  const store::Schema schema = chosen_schema(choose);
  store::SegmentEntry entry;
  entry.number = kSegmentNumber;
  entry.collection = schema.collection;
  entry.row_count = reader.value()->row_count();
  entry.bytes = file_size;
  entry.marks = marks(choose, entry.row_count);
  const auto segment = Segment::open(folder, kFolder, kDatabase, entry, schema, kKey);
  if (!segment.ok()) {
    VW_CHECK(segment.status().code() == Code::kDamaged);
    return 0;
  }
  std::shared_ptr<Segment> with_graphs = segment.value();
  for (const store::VectorField& field : schema.vectors) {
    const auto next = with_graphs->with_graph(folder, kFolder, field.id, kGraphNumber + field.id);
    if (!next.ok()) continue;
    ByteReader head(graphs[field.id]);  // version, segment number, field
    VW_CHECK(head.get<uint8_t>() == 1 && head.get<uint64_t>() == kSegmentNumber && head.get<uint32_t>() == field.id);
    with_graphs = next.value();
  }
  use(*with_graphs, schema, choose);
  return 0;
}
