// Collections and their fields between JSON and the engine.
// Promise: the JSON of an existing collection is a valid body for collections/create, and it
// creates the same fields again.
// Design: docs/API.md section 2.
#pragma once

#include "engine/types.h"
#include "service/fields.h"
#include "service/json_writer.h"

namespace vw::service {

Result<CollectionSpec> read_spec(Fields& fields);
Result<SchemaChange> read_change(Fields& fields);
void write_spec(JsonWriter& out, const CollectionSpec& spec);

}  // namespace vw::service
