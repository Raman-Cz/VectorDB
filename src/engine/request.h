// The form in which a change goes into the log.
// Promise: what write_request stored is what read_requests returns, or an error. A request holds
// its complete result, so a replay never needs an older row.
// Design: docs/DESIGN.md sections 4 and 5.
//
// Collections and fields are named by number. The reader checks the form only. Whether a number
// exists and a dimension fits is checked against the schema when the request is applied.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <variant>
#include <vector>

#include "base/bytes.h"
#include "base/status.h"
#include "store/schema.h"

namespace vw {

inline constexpr uint32_t kMaxRowsPerRequest = 10'000;
inline constexpr uint32_t kMaxIdBytes = 512;

struct StoredVector {
  uint32_t field = 0;
  std::vector<float> values;  // prepared: unit length for cosine
  friend bool operator==(const StoredVector&, const StoredVector&) = default;
};
struct StoredText {
  uint32_t field = 0;
  std::string text;
  friend bool operator==(const StoredText&, const StoredText&) = default;
};
struct StoredRow {
  std::string id;
  std::vector<StoredVector> vectors;  // in rising order of the field number
  std::vector<StoredText> texts;      // in rising order of the field number
  Bytes metadata;                     // the stored form of filter::write_object
  friend bool operator==(const StoredRow&, const StoredRow&) = default;
};

// Each id occurs once. An existing row with the same id is replaced.
struct PutRows {
  uint64_t collection = 0;
  std::vector<StoredRow> rows;
  friend bool operator==(const PutRows&, const PutRows&) = default;
};
// Each id occurs once, and each row existed when the request was logged.
struct DeleteRows {
  uint64_t collection = 0;
  std::vector<std::string> ids;
  friend bool operator==(const DeleteRows&, const DeleteRows&) = default;
};
// Creates the collection, or replaces its schema by the changed one.
struct SetSchema {
  store::Schema schema;
  friend bool operator==(const SetSchema&, const SetSchema&) = default;
};
struct DropCollection {
  uint64_t collection = 0;
  friend bool operator==(const DropCollection&, const DropCollection&) = default;
};

using Request = std::variant<PutRows, DeleteRows, SetSchema, DropCollection>;

// Adds one request to the payload of a log group.
void write_request(ByteWriter& out, const Request& request);

// Reads the payload of one group. It must hold exactly `count` requests and nothing else.
// Any fault is kDamaged.
// `take` gets each request before the next one is read: a group of 64 MiB can hold 7 million small
// requests, and all together they need 17 times its size. A fault can come after `take` has seen the
// requests before it. An error of `take` ends the reading and is returned.
Status for_each_request(ByteSpan payload, uint32_t count, const std::function<Status(Request)>& take);
// All at once.
Result<std::vector<Request>> read_requests(ByteSpan payload, uint32_t count);

}  // namespace vw
