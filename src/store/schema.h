// The schema of a collection, and its stored form. The manifest and the log both use it.
// Promise: read_schema returns only a schema that passes check_schema.
// Design: docs/DESIGN.md sections 3 and 6.
//
// The metric and the field type are plain numbers here. The engine gives them their meaning and
// must check them after a read.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/status.h"

namespace vw::store {

inline constexpr uint32_t kMaxDim = 8192;
inline constexpr uint32_t kMaxVectorFields = 16;
inline constexpr uint32_t kMaxOtherFields = 256;  // text fields, and indexed fields
inline constexpr uint32_t kMaxNameBytes = 512;
inline constexpr uint32_t kMaxModelBytes = 512;

struct VectorField {
  uint32_t id = 0;  // never reused inside a collection, also not after a drop
  std::string name;
  uint32_t dim = 0;
  uint8_t metric = 0;
  std::string model;
  friend bool operator==(const VectorField&, const VectorField&) = default;
};
struct TextField {
  uint32_t id = 0;
  std::string name;
  friend bool operator==(const TextField&, const TextField&) = default;
};
struct IndexedField {
  uint32_t id = 0;
  std::string name;
  uint8_t type = 0;
  friend bool operator==(const IndexedField&, const IndexedField&) = default;
};
struct Schema {
  uint64_t collection = 0;  // never reused inside a database
  std::string name;
  uint64_t version = 0;     // the seq of its last change
  uint32_t next_field_id = 1;
  uint32_t default_vector = 0;  // field id; 0 means none
  std::vector<VectorField> vectors;
  std::vector<TextField> texts;
  std::vector<IndexedField> fields;
  friend bool operator==(const Schema&, const Schema&) = default;
};

// Numbers are unique over all three kinds, above 0 and below next_field_id. Names are unique
// inside their kind and not empty. The default vector exists or is 0. Sizes are inside the limits.
Status check_schema(const Schema& schema);

void write_schema(ByteWriter& out, const Schema& schema);
// Leaves the reader behind the schema. Any fault is kDamaged.
Result<Schema> read_schema(ByteReader& in);

}  // namespace vw::store
