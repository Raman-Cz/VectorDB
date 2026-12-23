#include "engine/search_sides.h"

#include "base/plant.h"
#include "engine/best_rows.h"

namespace vw {
namespace {

// The same rows in a bitmap of another size. New rows are not in the set.
Bitmap resized(const Bitmap& rows, uint32_t size) {
  if (rows.size() == size) return rows;
  Bitmap out(size);
  rows.for_each([&](uint32_t row) {
    if (row < size) out.set(row);
  });
  return out;
}

auto best_places(const CollectionView& view, uint32_t k) {
  const auto id_of = [&view](const RankedRow& row) { return view.sources[row.place.source]->id(row.place.row); };
  return best_rows<RankedRow>(k, id_of, VW_PLANT("engine.ties_between_sources_not_ordered"));
}

// All text fields of one search. It holds the text locks of the memtables, so they take no new rows.
class TextSearch {
 public:
  TextSearch(const CollectionView& view, const SearchPlan& plan, const Matching& rows,
             const std::function<bool()>& should_stop)
      : view_(view), plan_(plan), should_stop_([&should_stop] { return should_stop && should_stop(); }) {
    for (size_t i = 0; i < view.sources.size(); ++i) {
      locks_.push_back(view.sources[i]->text_lock());
      // The memtable can have more rows by now. They belong to later requests, so they are not visible.
      const uint32_t now = view.sources[i]->row_count();
      visible_.push_back(resized(rows.sources[i].visible, now));
      allowed_.push_back(resized(rows.sources[i].matching, now));
    }
  }

  Result<TextSide> run() {
    TextSide side;
    for (const Bitmap& rows : allowed_) side.possible.emplace_back(rows.size());
    // With one field, the best rows of the field are the answer. With more, a row can win by its sum.
    if (plan_.text_fields.size() == 1) {
      VW_ASSIGN(const text::TextResult result, search_field(plan_.text_fields[0], plan_.k, side));
      for (const text::Hit& hit : result.hits) side.best.push_back({{hit.part, hit.row}, hit.score});
    } else {
      VW_TRY(search_all_fields(side));
    }
    if (side.stopped && !VW_PLANT("engine.partial_text_scores_returned")) {
      side.best.clear();
      for (Bitmap& rows : side.possible) rows = Bitmap(rows.size());
    }
    return side;
  }

 private:
  // The hits name the source instead of the part.
  Result<text::TextResult> search_field(uint32_t field, uint32_t k, TextSide& side) const {
    std::vector<text::Part> parts;
    std::vector<uint32_t> source_of;
    for (uint32_t i = 0; i < view_.sources.size(); ++i) {
      const text::Source* source = view_.sources[i]->text_source(field);
      if (source == nullptr) continue;
      parts.push_back({source, visible_[i], allowed_[i]});
      source_of.push_back(i);
    }
    const uint32_t field_of_totals = VW_PLANT("engine.fields_share_statistics") ? plan_.text_fields[0] : field;
    const auto totals = view_.totals.texts.find(field_of_totals);
    if (parts.empty() || totals == view_.totals.texts.end()) return text::TextResult{};
    const auto id_of = [&](const text::Hit& hit) { return view_.sources[source_of[hit.part]]->id(hit.row); };
    const auto by_id = [&](const text::Hit& a, const text::Hit& b) { return id_of(a) < id_of(b); };
    VW_ASSIGN(text::TextResult result, text::search(parts, totals->second, plan_.words, k, by_id, should_stop_));
    side.stopped = side.stopped || result.stopped;
    for (size_t part = 0; part < parts.size(); ++part) side.possible[source_of[part]] |= result.found[part];
    for (text::Hit& hit : result.hits) hit.part = source_of[hit.part];
    return result;
  }

  Status search_all_fields(TextSide& side) const {
    std::vector<std::vector<double>> sums;
    for (const Bitmap& rows : allowed_) sums.emplace_back(rows.size());
    for (const uint32_t field : plan_.text_fields) {
      if (side.stopped) return {};
      VW_ASSIGN(const text::TextResult result, search_field(field, UINT32_MAX, side));
      for (const text::Hit& hit : result.hits) sums[hit.part][hit.row] += static_cast<double>(hit.score);
    }
    auto best = best_places(view_, plan_.k);
    for (uint32_t i = 0; i < sums.size(); ++i) {
      side.possible[i].for_each([&](uint32_t row) { best.add({{i, row}, static_cast<float>(sums[i][row])}); });
    }
    side.best = best.take();
    return {};
  }

  const CollectionView& view_;
  const SearchPlan& plan_;
  const std::function<bool()> should_stop_;
  std::vector<std::shared_lock<std::shared_mutex>> locks_;
  std::vector<Bitmap> visible_;  // for each source
  std::vector<Bitmap> allowed_;
};

}  // namespace

Result<VectorSide> search_by_vector(const CollectionView& view, const SearchPlan& plan, const Matching& rows,
                                    const std::function<bool()>& should_stop) {
  VectorSide side;
  // First all counts, so that they are complete also if the time ends during a scan.
  for (size_t i = 0; i < view.sources.size(); ++i) {
    Bitmap possible = view.sources[i]->with_vector(plan.vector_field->id, rows.sources[i].rows);
    possible &= rows.sources[i].matching;
    side.without_vector += rows.sources[i].matching.count() - possible.count();
    side.possible.push_back(std::move(possible));
  }
  VectorQuery query;
  query.field = plan.vector_field->id;
  query.vector = plan.query;
  query.k = plan.k;
  query.effort = plan.effort;
  query.exact = plan.exact;
  query.should_stop = should_stop;
  auto best = best_places(view, plan.k);
  for (uint32_t i = 0; i < view.sources.size() && !side.stopped; ++i) {
    if (side.possible[i].count() == 0) continue;
    if (should_stop && should_stop()) {
      side.stopped = true;
      break;
    }
    VW_ASSIGN(const VectorAnswer answer, view.sources[i]->search_vector(query, side.possible[i]));
    side.stopped = answer.stopped && !VW_PLANT("engine.stopped_scan_not_reported");
    (answer.used_graph ? side.used_graph : side.used_scan) = true;
    for (const VectorHit& hit : answer.hits) {
      if (!best.add({{i, hit.row}, hit.score})) break;  // the hits of a source come best first
    }
  }
  side.best = best.take();
  return side;
}

Result<TextSide> search_by_text(const CollectionView& view, const SearchPlan& plan, const Matching& rows,
                                const std::function<bool()>& should_stop) {
  return TextSearch(view, plan, rows, should_stop).run();
}

}  // namespace vw
