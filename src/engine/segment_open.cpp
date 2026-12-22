// Reading a segment. The store has checked the bytes and the positions. Here the values are checked:
// everything that the rest of the engine relies on (docs/CODE_RULES.md rule 8).
#include <algorithm>
#include <cmath>

#include "base/plant.h"
#include "engine/segment_rows.h"

namespace vw {
namespace {

// Every vector could have come from index::prepare_vector: finite numbers, no longer than 1e18, and
// for cosine a length of 1. A rounded unit vector is wrong by about 1e-7, so 1e-5 is a wide limit.
Status check_vectors(const index::VectorSet& set) {
  for (uint32_t slot = 0; slot < set.count; ++slot) {
    double squares = 0;
    bool finite = true;
    for (uint32_t i = 0; i < set.dim; ++i) {
      const auto number = static_cast<double>(set.at(slot)[i]);
      finite = finite && std::isfinite(number);
      squares += number * number;
    }
    const bool length_ok = set.metric == index::Metric::kCosine ? std::abs(squares - 1) < 1e-5 : squares <= 1.00001e36;
    if (!finite || !length_ok) return damaged("vector " + std::to_string(slot) + " has a number or a length that is not allowed");
  }
  return {};
}

class RowsReader {
 public:
  RowsReader(const store::SegmentReader& file, const store::Schema& schema, const store::SegmentEntry& entry)
      : file_(file), schema_(schema), entry_(entry) {}

  Status check_entry() const {
    if (file_.row_count() != entry_.row_count && !VW_PLANT("engine.segment_rows_not_compared")) {
      return damaged("the segment has " + std::to_string(file_.row_count()) + " rows, but the manifest says " +
                     std::to_string(entry_.row_count));
    }
    const std::vector<uint32_t>& marks = entry_.marks;
    const bool rising = std::adjacent_find(marks.begin(), marks.end(), std::greater_equal<>()) == marks.end();
    if (!rising || (!marks.empty() && marks.back() >= entry_.row_count)) {
      return damaged("the marks of the segment do not rise, or name a row that does not exist");
    }
    return {};
  }

  // Ids, metadata, and the types of declared fields. The type counts only for rows without a mark.
  Status check_rows() const {
    Bitmap marked(file_.row_count());
    for (const uint32_t row : entry_.marks) marked.set(row);
    const bool skip_ids = VW_PLANT("engine.segment_ids_not_checked");
    const bool skip_types = VW_PLANT("engine.declared_types_not_checked");
    const bool type_of_marked_rows = VW_PLANT("engine.marked_rows_need_types");
    for (uint32_t row = 0; row < file_.row_count(); ++row) {
      const Status id = check_id(file_.id(row));
      if (!id.ok() && !skip_ids) return damaged("row " + std::to_string(row) + ": " + id.message());
      VW_ASSIGN(const filter::Object object, filter::read_object(file_.metadata(row)));
      if (skip_types || (marked.test(row) && !type_of_marked_rows)) continue;
      for (const store::IndexedField& field : schema_.fields) {
        const auto value = object.find(field.name);
        if (value == object.end() || filter::accepts(type_of(field), value->second)) continue;
        return damaged("row " + std::to_string(row) + " has a value of another type in the field " + field.name);
      }
    }
    return {};
  }

  Status read_vectors(const store::VectorField& field, const sections::FieldList& fields, SegmentVectors& out) const {
    out.column = file_.vectors(field.id);
    const store::VectorColumn& column = *out.column;
    if (!sections::contains(fields.vectors, field.id)) return damaged("the field list does not name this field");
    if (column.dim != field.dim && !VW_PLANT("engine.segment_dimension_not_checked")) {
      return damaged("the vectors have " + std::to_string(column.dim) + " numbers, but the schema says " +
                     std::to_string(field.dim));
    }
    const bool every_row = column.rows.empty();
    const uint32_t count = every_row ? file_.row_count() : static_cast<uint32_t>(column.rows.size());
    out.set = {column.data.data(), count, column.dim, metric_of(field)};
    if (!VW_PLANT("engine.segment_vectors_not_checked")) VW_TRY(check_vectors(out.set));
    VW_ASSIGN(const Bytes bytes, file_.extra(sections::codes(field.id)));
    VW_ASSIGN(out.codes, index::CodeSet::read(bytes, count, column.dim, out.set.metric));
    out.rows = Bitmap(file_.row_count(), every_row);
    for (const uint32_t row : column.rows) out.rows.set(row);
    return {};
  }

  Status read_words(uint32_t field, const sections::FieldList& fields, SegmentWords& out) const {
    if (!sections::contains(fields.texts, field)) return damaged("the field list does not name this field");
    VW_ASSIGN(const Bytes bytes, file_.extra(sections::words(field)));
    ByteReader in(bytes);
    VW_ASSIGN(out.present, sections::read_bits(in, file_.row_count()));
    VW_ASSIGN(out.words, text::SealedText::read(in.get_bytes(in.remaining()), file_.row_count()));
    for (uint32_t row = 0; row < file_.row_count(); ++row) {
      if (out.words.length_of(row) > 0 && !out.present.test(row)) return damaged("a row without a text has words");
    }
    return {};
  }

 private:
  const store::SegmentReader& file_;
  const store::Schema& schema_;
  const store::SegmentEntry& entry_;
};

// The fields that both schemas know are the same. The one in the segment can be older than the one
// in the manifest. It can also be newer: a merge can run after a change that no flush has stored yet.
Status check_origin(const sections::Origin& origin, const sections::FieldList& fields, const store::Schema& schema) {
  const store::Schema& own = origin.schema;
  if (own.collection != schema.collection || own.name != schema.name) return damaged("the origin names another collection");
  if (sections::FieldList::of(own) != fields) return damaged("the origin and the field list name different fields");
  const auto same = [](const auto& a, const auto& b) {
    return std::ranges::all_of(a, [&](const auto& field) {
      const auto other = std::ranges::find(b, field.id, [](const auto& f) { return f.id; });
      return other == b.end() || *other == field;
    });
  };
  if (same(own.vectors, schema.vectors) && same(own.texts, schema.texts) && same(own.fields, schema.fields)) return {};
  return damaged("the origin describes a field in another way than the schema");
}

uint64_t memory_of(const store::SegmentReader& file, const std::map<uint32_t, SegmentVectors>& vectors,
                   const std::map<uint32_t, SegmentWords>& texts, const std::map<uint32_t, filter::FieldIndex>& indexes) {
  const auto bits = [](const Bitmap& rows) { return uint64_t{rows.words().capacity()} * sizeof(uint64_t); };
  uint64_t total = file.memory_bytes();
  for (const auto& [field, of_field] : vectors) total += of_field.codes.memory_bytes() + bits(of_field.rows);
  for (const auto& [field, of_field] : texts) total += of_field.words.memory_bytes() + bits(of_field.present);
  for (const auto& [field, index] : indexes) total += index.memory_bytes();
  return total;
}

}  // namespace

Result<std::shared_ptr<const Segment::Rows>> Segment::read_rows(Fs& fs, const std::string& folder,
                                                                const store::Id16& database_id,
                                                                const store::SegmentEntry& entry,
                                                                const store::Schema& schema, const HashKey& key) {
  auto rows = std::make_shared<Rows>();
  VW_ASSIGN(rows->file, store::SegmentReader::open(fs, folder, database_id, entry.number, key, entry.bytes));
  rows->database_id = database_id;
  rows->number = entry.number;
  rows->key = key;
  const store::SegmentReader& file = *rows->file;
  const RowsReader reader(file, schema, entry);
  VW_TRY(reader.check_entry());
  VW_TRY(reader.check_rows());
  VW_ASSIGN(const Bytes field_list, file.extra(sections::kFields));
  VW_ASSIGN(rows->fields, sections::FieldList::read(field_list));
  for (const store::VectorField& field : schema.vectors) {
    if (file.vectors(field.id) == nullptr) continue;  // no row has a vector in this field
    VW_TRY(reader.read_vectors(field, rows->fields, rows->vectors[field.id]).with_context("vector field " + field.name));
  }
  const std::vector<uint32_t> texts = file.text_fields();
  for (const store::TextField& field : schema.texts) {
    if (!sections::contains(texts, field.id)) continue;
    VW_TRY(reader.read_words(field.id, rows->fields, rows->texts[field.id]).with_context("text field " + field.name));
  }
  for (const store::IndexedField& field : schema.fields) {
    if (!sections::contains(rows->fields.indexed, field.id)) continue;  // declared after this file was made
    VW_ASSIGN(const Bytes bytes, file.extra(sections::index(field.id)));
    auto index = filter::FieldIndex::read(bytes, type_of(field), file.row_count());
    if (!index.ok()) return index.status().with_context("metadata field " + field.name);
    rows->indexes.emplace(field.id, std::move(index).value());
  }
  VW_ASSIGN(const Bytes origin_bytes, file.extra(sections::kOrigin));
  VW_ASSIGN(const sections::Origin origin, sections::Origin::read(origin_bytes));
  if (!VW_PLANT("engine.origin_not_checked")) VW_TRY(check_origin(origin, rows->fields, schema));
  rows->newest_seq = origin.newest_seq;
  rows->memory = memory_of(file, rows->vectors, rows->texts, rows->indexes);
  return std::shared_ptr<const Rows>(std::move(rows));
}

Result<std::shared_ptr<Segment>> Segment::open(Fs& fs, const std::string& folder, const store::Id16& database_id,
                                               const store::SegmentEntry& entry, const store::Schema& schema,
                                               const HashKey& key) {
  VW_TRY(check_kinds(schema));
  auto rows = read_rows(fs, folder, database_id, entry, schema, key);
  if (!rows.ok()) return rows.status().with_context("segment " + std::to_string(entry.number));
  auto marks = std::make_shared<Marks>(entry.row_count);
  if (!VW_PLANT("engine.manifest_marks_ignored")) {
    for (const uint32_t row : entry.marks) marks->add(row, 0);  // gone for every snapshot
  }
  return std::make_shared<Segment>(Token(), std::move(rows).value(), std::move(marks));
}

}  // namespace vw
