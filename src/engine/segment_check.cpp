// The full check of one segment, for the check command.
#include <algorithm>

#include "engine/segment_rows.h"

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

}  // namespace

Status Segment::check_all(const store::Schema& schema) const {
  const std::string name = "segment " + std::to_string(number());
  VW_TRY(rows_->file->check_all().with_context(name));
  ThreadPool pool(0);
  Pick all{this, {}};
  for (uint32_t row = 0; row < row_count(); ++row) all.rows.push_back(row);
  // Builds the index bytes for these fields again, and compares them with the stored ones.
  const auto check_part = [&](const store::Schema& part) -> Status {
    VW_ASSIGN(const store::SegmentContent content, build_content(part, {all}, rows_->key, pool));
    for (const auto& [section, built] : content.extra) {
      // These name all fields, and this is a part of them. The open has checked them.
      if (section == sections::kFields || section == sections::kOrigin) continue;
      VW_ASSIGN(const Bytes stored, rows_->file->extra(section));
      if (stored != built) return damaged("section " + section + " does not fit the rows");
    }
    return {};
  };
  store::Schema part = schema;
  part.vectors.clear();
  part.texts.clear();
  std::erase_if(part.fields, [&](const store::IndexedField& field) { return !rows_->indexes.contains(field.id); });
  VW_TRY(check_part(part).with_context(name));
  part.fields.clear();
  for (const store::TextField& field : schema.texts) {
    if (!rows_->texts.contains(field.id)) continue;
    part.texts = {field};
    VW_TRY(check_part(part).with_context(name));
  }
  for (const auto& [field, vectors] : rows_->vectors) VW_TRY(check_codes(vectors).with_context(name));
  return {};
}

}  // namespace vw
