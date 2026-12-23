#include "engine/double_ids.h"

#include <algorithm>
#include <map>
#include <set>

#include "base/plant.h"
#include "engine/segment.h"

namespace vw {
namespace {

constexpr size_t kNamedIds = 20;

struct Places {
  uint64_t rows = 0;
  std::set<std::string> files;
};

std::string name_of(const RowSource& source) {
  const auto* segment = dynamic_cast<const Segment*>(&source);
  return segment == nullptr ? "the logs" : store::file_name(store::FileKind::kSegment, segment->number());
}

// Keeps each value that is there more than once, in the same memory.
void keep_doubles(std::vector<uint64_t>& values) {
  std::ranges::sort(values);
  size_t kept = 0;
  for (size_t begin = 0; begin < values.size();) {
    const uint64_t value = values[begin];
    size_t end = begin + 1;
    while (end < values.size() && values[end] == value) ++end;
    if (end - begin > 1) values[kept++] = value;
    begin = end;
  }
  values.resize(kept);
}

std::string line_of(const std::string& collection, std::string_view id, const Places& places) {
  std::string files;
  for (const std::string& file : places.files) files += (files.empty() ? "" : " and ") + file;
  return "the row " + std::string(id) + " of the collection " + collection + " is visible " + std::to_string(places.rows) + " times, in " + files +
         ". The mark of an older version is missing";
}

}  // namespace

Result<std::vector<std::string>> find_double_ids(const VisibleRows& rows, const IdHash& hash, MemoryBudget& budget, uint64_t keep_free) {
  std::vector<Bitmap> visible;
  uint64_t count = 0;
  for (const RowSource* source : rows.sources) {
    visible.push_back(source->visible_rows(rows.seq, source->row_count()));
    count += visible.back().count();
  }
  if (count < 2) return std::vector<std::string>();
  VW_ASSIGN(const Reservation memory, budget.reserve(count * sizeof(uint64_t), keep_free));
  const auto for_each_row = [&](const auto& look) {
    for (size_t i = 0; i < visible.size(); ++i) {
      visible[i].for_each([&](uint32_t row) { look(*rows.sources[i], rows.sources[i]->id(row)); });
    }
  };

  std::vector<uint64_t> doubles;
  doubles.reserve(count);
  for_each_row([&](const RowSource&, std::string_view id) { doubles.push_back(hash(id)); });
  keep_doubles(doubles);
  std::vector<std::string> lines;
  if (doubles.empty() || VW_PLANT("engine.double_ids_not_found")) return lines;

  // Two ids can have the same hash. So the ids themselves decide.
  const size_t unnamed = doubles.size() - std::min(doubles.size(), kNamedIds);
  doubles.resize(doubles.size() - unnamed);
  std::map<std::string, Places, std::less<>> found;
  for_each_row([&](const RowSource& source, std::string_view id) {
    if (!std::ranges::binary_search(doubles, hash(id))) return;
    auto place = found.find(id);
    if (place == found.end()) place = found.emplace(id, Places()).first;
    ++place->second.rows;
    place->second.files.insert(name_of(source));
  });
  for (const auto& [id, places] : found) {
    if (places.rows > 1 || VW_PLANT("engine.equal_hash_is_equal_id")) lines.push_back(line_of(rows.collection, id, places));
  }
  // Here only the hashes were compared. With 10 million rows, one false pair in 370,000 checks.
  if (unnamed > 0) lines.push_back(std::to_string(unnamed) + " more ids of the collection " + rows.collection + " are visible more than once");
  return lines;
}

}  // namespace vw
