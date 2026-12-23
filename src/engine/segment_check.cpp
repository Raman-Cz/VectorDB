// The full check of one segment, for the check command.
#include <algorithm>

#include "base/plant.h"
#include "engine/segment_rows.h"
#include "filter/stored_value.h"

namespace vw {
namespace {

// Stored vectors that a scan with codes and a scan without them must agree on.
constexpr uint32_t kCodeQueries = 8;

// The codes are wrong if they make a scan miss a row. Their bytes cannot be compared with new ones:
// another processor may round them in another way.
Status check_codes(const SegmentVectors& vectors) {
  index::SearchOptions options;
  for (uint32_t i = 0; i < std::min(kCodeQueries, vectors.set.count); ++i) {
    const auto slot = static_cast<uint32_t>(uint64_t{i} * vectors.set.count / kCodeQueries);
    const std::span<const float> query(vectors.set.at(slot), vectors.set.dim);
    VW_ASSIGN(const index::SearchResult fast, index::scan(vectors.set, &vectors.codes, query, options));
    VW_ASSIGN(const index::SearchResult full, index::scan(vectors.set, nullptr, query, options));
    const bool same = std::equal(fast.hits.begin(), fast.hits.end(), full.hits.begin(), full.hits.end(),
                                 [](const index::Hit& a, const index::Hit& b) { return a.slot == b.slot; });
    if (!same) return damaged("the codes do not fit the vectors");
  }
  return {};
}

// Builds the index again and compares the bytes.
Status check_index(uint32_t rows, const store::IndexedField& field, filter::FieldFinder& finder, const Bytes& stored) {
  finder.look_for(field.name);
  const auto value_of = [&](uint32_t row) { return finder.value_of(row); };
  VW_ASSIGN(const filter::FieldIndex index, filter::FieldIndex::build(type_of(field), rows, value_of));
  ByteWriter built;
  index.write(built);
  return std::ranges::equal(built.span(), stored) ? Status() : damaged("it does not fit the metadata");
}

// Stands for a set of (word, row, count). Two equal sets have equal sums, in any order. Two different
// sets have equal sums only by a chance of 1 in 2^64. So a check needs no second index in memory.
class PostingSum {
 public:
  explicit PostingSum(const HashKey& key) : key_(key) {}
  void add(std::string_view word, uint32_t row, uint32_t count) {
    ByteWriter bytes;
    bytes.put(row);
    bytes.put(count);
    bytes.put_bytes(as_bytes(word));
    sum_ += siphash(bytes.span(), key_);
  }
  friend bool operator==(const PostingSum& a, const PostingSum& b) { return a.sum_ == b.sum_; }

 private:
  const HashKey& key_;
  uint64_t sum_ = 0;
};

// Splits each text into words again, and compares them with the index.
Status check_words(const Segment& segment, uint32_t field, const text::SealedText& index, const HashKey& key) {
  PostingSum in_texts(key);
  PostingSum in_index(key);
  VW_ASSIGN(const std::unique_ptr<TextReader> texts, segment.open_texts());
  for (uint32_t row = 0; row < segment.row_count(); ++row) {
    VW_ASSIGN(const std::optional<std::string> text, texts->text(field, row));
    const text::Counted counted = text ? text::count_words(*text) : text::Counted();
    if (counted.length != index.length_of(row)) {
      return damaged("it has a wrong number of words for row " + std::to_string(row));
    }
    for (const auto& item : counted.words) in_texts.add(item.word, row, item.count);
  }
  for (const auto cursor = index.words(); !cursor->at_end(); cursor->next()) {
    cursor->visit([&](const text::Posting& posting) { in_index.add(cursor->word(), posting.row, posting.count); });
  }
  return in_texts == in_index ? Status() : damaged("it does not fit the texts");
}

}  // namespace

Status Segment::check_all(const store::Schema& schema) const {
  const std::string name = "segment " + std::to_string(number());
  VW_TRY(rows_->file->check_all().with_context(name));
  filter::FieldFinder finder(row_count(), [&](uint32_t row) { return metadata(row); });
  for (const store::IndexedField* field : sections::fields_by_name(schema)) {
    if (!rows_->indexes.contains(field->id)) continue;
    const std::string section = sections::index(field->id);
    VW_ASSIGN(const Bytes stored, rows_->file->extra(section));
    VW_TRY(check_index(row_count(), *field, finder, stored).with_context(name + ", section " + section));
  }
  for (const auto& [field, words] : rows_->texts) {
    const Status fits = check_words(*this, field, words.words, rows_->key);
    VW_TRY(fits.with_context(name + ", section " + sections::words(field)));
  }
  for (const auto& [field, vectors] : rows_->vectors) VW_TRY(check_codes(vectors).with_context(name));
  return {};
}

}  // namespace vw
