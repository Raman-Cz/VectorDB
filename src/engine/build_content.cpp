// The content of every new segment. A flush, a merge, a purge and salvage all come here (D29).
#include <algorithm>

#include "base/plant.h"
#include "base/utf8.h"
#include "engine/segment.h"
#include "engine/segment_sections.h"

namespace vw {
namespace {

constexpr uint64_t kTextsPerPiece = 256;  // texts that one thread splits into words in one go

class ContentBuilder {
 public:
  ContentBuilder(const store::Schema& schema, const std::vector<Pick>& picks, const HashKey& key, ThreadPool& pool)
      : schema_(schema), picks_(picks), key_(key), pool_(pool) {}

  Result<store::SegmentContent> build() {
    VW_TRY(add_rows());
    for (const store::VectorField& field : schema_.vectors) VW_TRY(add_vectors(field));
    for (const store::TextField& field : schema_.texts) VW_TRY(add_text(field.id));
    VW_TRY(add_indexes());
    add_field_list();
    return std::move(content_);
  }

 private:
  uint32_t rows() const { return static_cast<uint32_t>(content_.ids.size()); }

  // Calls visit(source, row in the source) for each new row, in order, until it returns an error.
  template <class Visit>
  Status each_row(const Visit& visit) const {
    for (const Pick& pick : picks_) {
      for (const uint32_t row : pick.rows) VW_TRY(visit(*pick.source, row));
    }
    return {};
  }

  Status add_rows() {
    uint64_t total = 0;
    for (const Pick& pick : picks_) {
      if (pick.source == nullptr) return invalid("a pick has no source");
      const uint32_t count = pick.source->row_count();
      const bool inside = std::all_of(pick.rows.begin(), pick.rows.end(), [&](uint32_t row) { return row < count; });
      if (!inside) return invalid("a pick names a row that its source does not have");
      total += pick.rows.size();
    }
    if (total >= UINT32_MAX) return invalid("too many rows for one segment");
    content_.ids.reserve(total);
    content_.metadata.reserve(total);
    return each_row([&](const RowSource& source, uint32_t row) -> Status {
      content_.ids.emplace_back(source.id(row));
      const ByteSpan metadata = source.metadata(row);
      content_.metadata.emplace_back(metadata.begin(), metadata.end());
      return {};
    });
  }

  Status add_vectors(const store::VectorField& field) {
    store::VectorColumn column;
    column.dim = field.dim;
    uint32_t next = 0;
    VW_TRY(each_row([&](const RowSource& source, uint32_t row) -> Status {
      const std::span<const float> vector = source.vector(field.id, row);
      if (!vector.empty()) {
        if (vector.size() != field.dim) return invalid("a row has another dimension than the field " + field.name);
        if (column.data.empty()) column.data.reserve(static_cast<size_t>(rows() - next) * field.dim);
        column.data.insert(column.data.end(), vector.begin(), vector.end());
        column.rows.push_back(next);
      }
      ++next;
      return {};
    }));
    if (column.rows.empty()) return {};
    const index::VectorSet set{column.data.data(), static_cast<uint32_t>(column.rows.size()), field.dim, metric_of(field)};
    ByteWriter codes;
    index::CodeSet::build(set, pool_).write(codes);
    content_.extra[sections::codes(field.id)] = codes.take();
    if (column.rows.size() == rows()) column.rows.clear();  // the store's sign for "every row has one"
    content_.vectors.emplace(field.id, std::move(column));
    return {};
  }

  Status add_text(uint32_t field) {
    std::vector<std::optional<std::string>> texts;
    texts.reserve(rows());
    Bitmap present(rows());
    VW_TRY(each_row([&](const RowSource& source, uint32_t row) -> Status {
      if (source.has_text(field, row)) {
        present.set(static_cast<uint32_t>(texts.size()));
        VW_ASSIGN(auto text, source.text(field, row));
        if (!text) return damaged("a text of row " + std::to_string(row) + " is missing");
        texts.push_back(std::move(text));
      } else {
        texts.emplace_back();
      }
      return {};
    }));
    if (present.count() == 0) return {};
    std::vector<text::Counted> counted(rows());
    pool_.parallel_for(rows(), kTextsPerPiece, [&](uint64_t begin, uint64_t end) {
      for (uint64_t row = begin; row < end; ++row) {
        if (texts[row]) counted[row] = text::count_words(*texts[row]);
      }
    });
    ByteWriter words;
    sections::write_bits(words, present);
    text::SealedText::build(counted, key_).write(words);
    content_.extra[sections::words(field)] = words.take();
    content_.texts.emplace(field, std::move(texts));
    return {};
  }

  Status add_indexes() {
    if (schema_.fields.empty()) return {};
    std::vector<std::vector<std::optional<filter::Value>>> values(schema_.fields.size());
    for (auto& of_field : values) of_field.resize(rows());
    for (uint32_t row = 0; row < rows(); ++row) {
      VW_ASSIGN(filter::Object object, filter::read_object(content_.metadata[row]));
      for (size_t i = 0; i < values.size(); ++i) {
        const auto entry = object.find(schema_.fields[i].name);
        if (entry != object.end()) values[i][row] = std::move(entry->second);
      }
    }
    for (size_t i = 0; i < values.size(); ++i) {
      const store::IndexedField& field = schema_.fields[i];
      auto index = filter::FieldIndex::build(type_of(field), values[i]);
      if (!index.ok()) return index.status().with_context(field.name);
      ByteWriter out;
      index->write(out);
      content_.extra[sections::index(field.id)] = out.take();
    }
    return {};
  }

  void add_field_list() {
    sections::FieldList fields;
    for (const store::VectorField& field : schema_.vectors) fields.vectors.push_back(field.id);
    for (const store::TextField& field : schema_.texts) fields.texts.push_back(field.id);
    for (const store::IndexedField& field : schema_.fields) fields.indexed.push_back(field.id);
    for (auto* list : {&fields.vectors, &fields.texts, &fields.indexed}) std::sort(list->begin(), list->end());
    ByteWriter out;
    fields.write(out);
    content_.extra[sections::kFields] = out.take();
  }

  const store::Schema& schema_;
  const std::vector<Pick>& picks_;
  const HashKey& key_;
  ThreadPool& pool_;
  store::SegmentContent content_;
};

}  // namespace

Result<store::SegmentContent> build_content(const store::Schema& schema, const std::vector<Pick>& picks,
                                            const HashKey& key, ThreadPool& pool) {
  VW_TRY(check_kinds(schema));
  return ContentBuilder(schema, picks, key, pool).build();
}

}  // namespace vw
