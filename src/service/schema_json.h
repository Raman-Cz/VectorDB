// Collections and their fields between JSON and the engine.
// Promise: the JSON of an existing collection is a valid body for collections/create, and it
// creates the same fields again.
// Design: docs/API.md section 2.
#pragma once

#include "engine/database.h"
#include "service/fields.h"
#include "service/json_writer.h"

namespace vw::service {

Result<CollectionSpec> read_spec(Fields& fields);
Result<SchemaChange> read_change(Fields& fields);
void write_spec(JsonWriter& out, const CollectionSpec& spec);

// The stats, or an error if the database is closed. Database::stats() has no error, and its answer for
// a closed database looks like an empty database.
Result<Stats> stats_of(const Database& database);

// kNotFound if there is no such collection.
Result<CollectionSpec> spec_of(const Database& database, const std::string& collection);
// True if both have the same fields with the same properties, in any order. The order says when a
// field was added, and it changes no answer. The names of the collections do not count.
bool same_schema(CollectionSpec a, CollectionSpec b);

}  // namespace vw::service
