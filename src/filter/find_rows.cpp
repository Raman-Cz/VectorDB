#include "base/check.h"
#include "base/plant.h"
#include "filter/check.h"
#include "filter/filter.h"
#include "filter/prepared.h"
#include "filter/stop_check.h"

namespace vw::filter {
namespace {

Bitmap without(Bitmap rows, Bitmap removed) {
  removed.flip();
  rows &= removed;
  return rows;
}

// What is known about the candidates of one part of a filter. After a stop, some candidates are
// not in `checked`. Nobody may guess their answer: a `not` would turn a guess into a wrong row.
struct Answer {
  Bitmap yes;      // the part is true; all of these rows are in `checked`
  Bitmap checked;  // the answer is known
};

class RowFinder {
 public:
  RowFinder(const std::map<std::string, const FieldIndex*>& indexes,
            const std::function<ByteSpan(uint32_t)>& stored_metadata, StopCheck& stop)
      : indexes_(indexes), stored_metadata_(stored_metadata), stop_(stop) {}

  // Rows are read one by one only where no index helps, and only while they can still change the
  // answer.
  Answer find(const Filter& filter, Bitmap candidates) {
    if (!uses_index(filter)) return read_rows(filter, candidates);
    switch (filter.op) {
      case Op::kAnd: return find_all(filter, std::move(candidates));
      case Op::kOr: return find_any(filter, std::move(candidates));
      case Op::kNot: return find_opposite(filter, std::move(candidates));
      default: break;
    }
    Bitmap rows = indexes_.at(filter.field)->find(filter, stop_);
    if (stop_.stopped()) return {Bitmap(candidates.size()), Bitmap(candidates.size())};
    rows &= candidates;
    return {std::move(rows), std::move(candidates)};
  }

 private:
  // True if an index can answer at least one part.
  bool uses_index(const Filter& filter) const {
    if (filter.children.empty()) return indexes_.contains(filter.field);
    for (const Filter& child : filter.children) {
      if (uses_index(child)) return true;
    }
    return false;
  }

  Answer read_rows(const Filter& filter, const Bitmap& candidates) {
    Answer answer = {Bitmap(candidates.size()), Bitmap(candidates.size())};
    if (stop_.ask()) return answer;  // many parts without candidates also cost time
    PreparedFilter prepared(filter, stop_);
    candidates.for_each([&](uint32_t row) {
      if (stop_.stopped()) return;
      const bool is_match = prepared.matches(stored_metadata_(row), stop_);
      if (stop_.stopped()) return;  // this row was not checked to its end
      answer.checked.set(row);
      if (is_match) answer.yes.set(row);
    });
    return answer;
  }

  // Calls visit for the parts that an index helps with first, then for the slow ones.
  template <class Visit>
  void fast_parts_first(const Filter& filter, const Visit& visit) {
    for (const bool fast : {true, false}) {
      for (const Filter& child : filter.children) {
        if (uses_index(child) == fast) visit(child);
      }
    }
  }

  Answer find_opposite(const Filter& filter, Bitmap candidates) {
    VW_CHECK(filter.children.size() == 1);
    Answer inner = find(filter.children.front(), candidates);
    if (!VW_PLANT("filter.unchecked_row_through_not")) candidates = inner.checked;
    return {without(std::move(candidates), std::move(inner.yes)), std::move(inner.checked)};
  }

  // `open`: every part so far is true. A row leaves `open` when a part is false or not known.
  Answer find_all(const Filter& filter, Bitmap candidates) {
    Bitmap open = candidates;
    fast_parts_first(filter, [&](const Filter& child) {
      Answer part = find(child, open);
      candidates = without(std::move(candidates), without(std::move(open), std::move(part.checked)));
      open = std::move(part.yes);
    });
    return {std::move(open), std::move(candidates)};
  }

  // `open`: every part so far is false. A row leaves `open` when a part is true or not known.
  Answer find_any(const Filter& filter, Bitmap candidates) {
    Bitmap rows(candidates.size());
    Bitmap open = candidates;
    fast_parts_first(filter, [&](const Filter& child) {
      Answer part = find(child, open);
      rows |= part.yes;
      candidates = without(std::move(candidates), without(std::move(open), part.checked));
      open = without(std::move(part.checked), std::move(part.yes));
    });
    return {std::move(rows), std::move(candidates)};
  }

  const std::map<std::string, const FieldIndex*>& indexes_;
  const std::function<ByteSpan(uint32_t)>& stored_metadata_;
  StopCheck& stop_;
};

}  // namespace

Result<FoundRows> find_rows(const Filter& filter, uint32_t row_count,
                            const std::map<std::string, const FieldIndex*>& indexes,
                            const std::function<ByteSpan(uint32_t)>& stored_metadata,
                            const std::function<bool()>& should_stop) {
  for (const auto& [field, index] : indexes) {
    if (index == nullptr) return invalid("filter: the index of " + quoted(field) + " is missing");
    if (index->row_count() == row_count || VW_PLANT("filter.index_size_not_checked")) continue;
    return invalid("filter: the index of " + quoted(field) + " has another number of rows");
  }
  VW_CHECK(stored_metadata != nullptr && should_stop != nullptr);
  StopCheck stop(should_stop);
  Answer answer = RowFinder(indexes, stored_metadata, stop).find(filter, Bitmap(row_count, true));
  return FoundRows{std::move(answer.yes), stop.stopped()};
}

}  // namespace vw::filter
