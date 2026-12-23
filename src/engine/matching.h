// Which rows of a snapshot pass a filter.
// Promise: a row that is not visible, or that fails the filter, is never in the answer. Rows are
// missing only if `stopped` is true.
// Design: docs/DESIGN.md section 11.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "engine/snapshot.h"

namespace vw {

struct SourceRows {
  uint32_t rows = 0;  // the row count that was seen; a memtable can have more by now
  Bitmap visible;
  Bitmap matching;    // visible, and passes the filter
};
struct Matching {
  std::vector<SourceRows> sources;  // one for each source of the view
  bool stopped = false;             // some rows were not checked
};

// Without a filter, every visible row matches. `should_stop` may be empty.
Result<Matching> match_rows(const CollectionView& view, uint64_t seq, const std::optional<filter::Filter>& filter,
                            const std::function<bool()>& should_stop);

// The field names of the filter that the schema does not declare and that no visible row has. A null
// counts as "has".
struct UnknownFields {
  std::vector<std::string> names;
  bool stopped = false;  // some rows were not looked at, so no name is known to be unknown
};
UnknownFields unknown_fields(const CollectionView& view, const Matching& rows, const filter::Filter& filter,
                             const std::function<bool()>& should_stop);

// The field with this name, or null.
template <class Field>
const Field* field_named(const std::vector<Field>& fields, const std::string& name) {
  for (const Field& field : fields) {
    if (field.name == name) return &field;
  }
  return nullptr;
}
// kNotFound if there is none.
Result<const store::VectorField*> vector_field_named(const store::Schema& schema, const std::string& name);

}  // namespace vw
