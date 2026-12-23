#include "base/plant.h"
#include "store/segment_format.h"

namespace vw::store::format {

Result<std::vector<uint32_t>> build_id_table(uint32_t rows, const std::function<std::string_view(uint32_t)>& id_of,
                                             const HashKey& key) {
  const uint64_t places = id_table_places(rows);
  std::vector<uint32_t> table(places, 0);
  const uint64_t limit = 16 * uint64_t{rows} + 1024;
  uint64_t steps = 0;
  for (uint32_t row = 0; row < rows; ++row) {
    const std::string_view id = id_of(row);
    uint64_t place = first_place(id, key, places);
    // At least half of the places stay empty, so this loop ends.
    for (; table[place] != 0; place = (place + 1) & (places - 1)) {
      const uint32_t other = table[place] - 1;
      if (id_of(other) == id && !VW_PLANT("store.repeated_id_accepted")) {
        return invalid("the rows " + std::to_string(other) + " and " + std::to_string(row) + " have the same id");
      }
      if (++steps > limit && !VW_PLANT("store.id_steps_not_limited")) {
        return invalid("the ids collide on purpose: their table needs more than " + std::to_string(limit) +
                       " steps for " +
                       std::to_string(rows) + " rows");
      }
    }
    table[place] = row + 1;
    ++steps;
  }
  return table;
}

}  // namespace vw::store::format
