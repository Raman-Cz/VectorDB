// The rules for collections and fields.
// Promise: every schema that this part returns passes store::check_schema and all rules of
// docs/API.md section 2. The number of a collection or a field is never given out twice.
// Design: docs/DESIGN.md section 3.
#pragma once

#include <cstdint>
#include <string>

#include "base/status.h"
#include "engine/rows.h"
#include "engine/types.h"
#include "store/schema.h"

namespace vw {

inline constexpr size_t kMaxCollections = 1000;

// 1 to 64 characters: letters of ASCII, digits, '_' and '-'. `what` names the thing in the message.
Status check_name(const std::string& name, const char* what);

// The schema of a new collection. `seq` is the request that creates it. A broken rule is
// kInvalidArgument, a passed limit is kTooLarge.
Result<store::Schema> make_schema(const CollectionSpec& spec, uint64_t collection, uint64_t seq);

// The schema after a change by the request `seq`. `totals` counts the rows that are visible now.
// The caller checks the stored values for `add_field` with check_values, because that reads rows.
// kNotFound: no such field. kAlreadyExists: the name of a new field is taken.
Result<store::Schema> change_schema(const store::Schema& schema, const SchemaChange& change, const Totals& totals,
                                    uint64_t seq);

// kInvalidArgument if a visible row has a value in `field.name` that the field would not accept.
// The message names one such row.
Status check_values(const IndexedFieldSpec& field, const RowSource& source, uint64_t seq);

// What a user gets back.
CollectionSpec spec_of(const store::Schema& schema);

// For schemas from the log. `before` is null for a new collection. A schema that cannot follow
// from `before` is kDamaged: a vector would then not fit its field.
Status check_next_schema(const store::Schema* before, const store::Schema& after, uint64_t seq);

// Null if the schema has no such field.
const store::VectorField* find_vector(const store::Schema& schema, const std::string& name);
const store::VectorField* find_vector(const store::Schema& schema, uint32_t id);
const store::TextField* find_text(const store::Schema& schema, const std::string& name);
const store::TextField* find_text(const store::Schema& schema, uint32_t id);

}  // namespace vw
