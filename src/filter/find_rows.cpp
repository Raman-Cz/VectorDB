#include "base/check.h"
#include "base/plant.h"
#include "filter/filter.h"

namespace vw::filter {
namespace {

Bitmap without(Bitmap rows, Bitmap removed) {
  removed.flip();
  rows &= removed;
  return rows;
}

class RowFinder {
 public:
  RowFinder(const std::map<std::string, const FieldIndex*>& indexes,
            const std::function<ByteSpan(uint32_t)>& stored_metadata)
      : indexes_(indexes), stored_metadata_(stored_metadata) {}

  // The rows of `candidates` that pass the filter. Rows are read one by one only where no index
  // helps, and only while they can still change the answer.
  Bitmap find(const Filter& filter, const Bitmap& candidates) const {
    if (!uses_index(filter)) return read_rows(filter, candidates);
    switch (filter.op) {
      case Op::kAnd: return find_all(filter, candidates);
      case Op::kOr: return find_any(filter, candidates);
      case Op::kNot:
        VW_CHECK(filter.children.size() == 1);
        return without(candidates, find(filter.children.front(), candidates));
      default: break;
    }
    Bitmap rows = indexes_.at(filter.field)->find(filter);
    rows &= candidates;
    return rows;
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

  Bitmap read_rows(const Filter& filter, const Bitmap& candidates) const {
    Bitmap rows(candidates.size());
    candidates.for_each([&](uint32_t row) {
      if (matches_stored(filter, stored_metadata_(row))) rows.set(row);
    });
    return rows;
  }

  // Calls visit for the parts that an index helps with first, then for the slow ones.
  template <class Visit>
  void fast_parts_first(const Filter& filter, const Visit& visit) const {
    for (const bool fast : {true, false}) {
      for (const Filter& child : filter.children) {
        if (uses_index(child) == fast) visit(child);
      }
    }
  }

  Bitmap find_all(const Filter& filter, Bitmap rows) const {
    fast_parts_first(filter, [&](const Filter& child) { rows = find(child, rows); });
    return rows;
  }

  Bitmap find_any(const Filter& filter, Bitmap open) const {
    Bitmap rows(open.size());
    fast_parts_first(filter, [&](const Filter& child) {
      const Bitmap found = find(child, open);
      rows |= found;
      open = without(std::move(open), found);
    });
    return rows;
  }

  const std::map<std::string, const FieldIndex*>& indexes_;
  const std::function<ByteSpan(uint32_t)>& stored_metadata_;
};

}  // namespace

Result<Bitmap> find_rows(const Filter& filter, uint32_t row_count,
                         const std::map<std::string, const FieldIndex*>& indexes,
                         const std::function<ByteSpan(uint32_t)>& stored_metadata) {
  for (const auto& [field, index] : indexes) {
    if (index == nullptr) return invalid("filter: the index of '" + field + "' is missing");
    if (index->row_count() == row_count || VW_PLANT("filter.index_size_not_checked")) continue;
    return invalid("filter: the index of '" + field + "' has another number of rows");
  }
  return RowFinder(indexes, stored_metadata).find(filter, Bitmap(row_count, true));
}

}  // namespace vw::filter
