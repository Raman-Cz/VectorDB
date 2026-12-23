// Stored form of a request:
//   kind        1 byte   1 put, 2 delete, 3 set schema, 4 drop collection
//   collection  8 bytes  (not for kind 3, whose schema holds it)
//   then by kind:
//   put:     row count (8), then for each row: id, vector count (8), vectors, text count (8),
//            texts, metadata length (4), metadata
//            vector: field (4), number of values (8), values (4 each); text: field (4), text
//   delete:  id count (8), ids
//   schema:  store::write_schema
//   An id and a text are a length (4) and the bytes.
#include "engine/request.h"

#include <algorithm>
#include <cmath>
#include <string_view>

#include "base/plant.h"

namespace vw {
namespace {

enum class Kind : uint8_t { kPut = 1, kDelete = 2, kSetSchema = 3, kDrop = 4 };

constexpr uint64_t kMaxTextBytes = uint64_t{4} << 20;
constexpr uint64_t kMaxStoredMetadata = uint64_t{2} << 20;
constexpr uint64_t kMinRowBytes = 4 + 8 + 8 + 4;
constexpr uint64_t kMinVectorBytes = 4 + 8;
constexpr uint64_t kMinTextBytes = 4 + 4;

void write_row(ByteWriter& out, const StoredRow& row) {
  out.put_string(row.id);
  out.put(uint64_t{row.vectors.size()});
  for (const StoredVector& vector : row.vectors) {
    out.put(vector.field);
    out.put(uint64_t{vector.values.size()});
    for (const float value : vector.values) out.put(value);
  }
  out.put(uint64_t{row.texts.size()});
  for (const StoredText& text : row.texts) {
    out.put(text.field);
    out.put_string(text.text);
  }
  out.put_string(as_text(row.metadata));
}

std::string read_id(ByteReader& in) {
  std::string id(in.get_string(kMaxIdBytes));
  if (id.empty()) in.fail();
  return id;
}

// A second row with the same id would have no meaning. This sorts instead of using a hash table:
// clients choose the ids, and could choose many that collide in a hash without a secret.
bool all_unique(std::vector<std::string_view> ids) {
  std::sort(ids.begin(), ids.end());
  return std::adjacent_find(ids.begin(), ids.end()) == ids.end() || VW_PLANT("engine.repeated_id_accepted");
}

StoredRow read_row(ByteReader& in) {
  StoredRow row;
  row.id = read_id(in);
  uint32_t last = 0;  // field numbers start at 1 and rise, so none occurs twice
  const auto next_field = [&] {
    const auto field = in.get<uint32_t>();
    if (field <= last && !VW_PLANT("engine.field_order_not_checked")) in.fail();
    last = field;
    return field;
  };
  for (uint64_t left = in.get_count(kMinVectorBytes); left > 0 && in.ok(); --left) {
    StoredVector& vector = row.vectors.emplace_back();
    vector.field = next_field();
    const uint64_t size = in.get_count(sizeof(float));
    if (size == 0 || size > store::kMaxDim) in.fail();
    if (!in.ok()) break;
    vector.values.resize(size);
    for (float& value : vector.values) {
      value = in.get<float>();
      if (!std::isfinite(value) && !VW_PLANT("engine.infinite_vector_accepted")) in.fail();
    }
  }
  last = 0;
  for (uint64_t left = in.get_count(kMinTextBytes); left > 0 && in.ok(); --left) {
    StoredText& text = row.texts.emplace_back();
    text.field = next_field();
    text.text = in.get_string(kMaxTextBytes);
  }
  const ByteSpan metadata = as_bytes(in.get_string(kMaxStoredMetadata));
  row.metadata.assign(metadata.begin(), metadata.end());
  return row;
}

Result<Request> read_request(ByteReader& in) {
  const Kind kind{in.get<uint8_t>()};
  if (kind == Kind::kSetSchema) {
    SetSchema request;
    VW_ASSIGN(request.schema, store::read_schema(in));
    return Request(std::move(request));
  }
  const auto collection = in.get<uint64_t>();
  if (collection == 0) in.fail();
  std::vector<std::string_view> ids;
  switch (kind) {
    case Kind::kPut: {
      PutRows request;
      request.collection = collection;
      const uint64_t count = in.get_count(kMinRowBytes);
      if (count > kMaxRowsPerRequest) in.fail();
      for (uint64_t i = 0; i < count && in.ok(); ++i) request.rows.push_back(read_row(in));
      for (const StoredRow& row : request.rows) ids.push_back(row.id);
      if (!all_unique(std::move(ids))) in.fail();
      return Request(std::move(request));
    }
    case Kind::kDelete: {
      // A delete by filter can name more rows than one request may put.
      DeleteRows request;
      request.collection = collection;
      const uint64_t count = in.get_count(sizeof(uint32_t) + 1);
      for (uint64_t i = 0; i < count && in.ok(); ++i) request.ids.push_back(read_id(in));
      ids.assign(request.ids.begin(), request.ids.end());
      if (!all_unique(std::move(ids))) in.fail();
      return Request(std::move(request));
    }
    case Kind::kDrop:
      return Request(DropCollection{collection});
    case Kind::kSetSchema:
      break;
  }
  return damaged("a request in the log has an unknown kind");
}

struct Writer {
  ByteWriter& out;
  void head(Kind kind, uint64_t collection) const {
    out.put(static_cast<uint8_t>(kind));
    out.put(collection);
  }
  void operator()(const PutRows& request) const {
    head(Kind::kPut, request.collection);
    out.put(uint64_t{request.rows.size()});
    for (const StoredRow& row : request.rows) write_row(out, row);
  }
  void operator()(const DeleteRows& request) const {
    head(Kind::kDelete, request.collection);
    out.put(uint64_t{request.ids.size()});
    for (const std::string& id : request.ids) out.put_string(id);
  }
  void operator()(const SetSchema& request) const {
    out.put(static_cast<uint8_t>(Kind::kSetSchema));
    store::write_schema(out, request.schema);
  }
  void operator()(const DropCollection& request) const { head(Kind::kDrop, request.collection); }
};

}  // namespace

void write_request(ByteWriter& out, const Request& request) { std::visit(Writer{out}, request); }

Status for_each_request(ByteSpan payload, uint32_t count, const std::function<Status(Request)>& take) {
  ByteReader in(payload);
  std::vector<Request> kept;  // only for a planted bug
  for (uint32_t i = 0; i < count; ++i) {
    // A hostile count ends here at the first missing byte, before anything large is reserved.
    auto request = read_request(in);
    if (!request.ok()) return request.status();
    if (!in.ok()) return damaged("request " + std::to_string(i) + " of a log group is incomplete or breaks a rule");
    if (VW_PLANT("engine_memory.group_stays_in_memory")) kept.push_back(request.value());
    VW_TRY(take(std::move(request).value()));
  }
  if (!in.at_end() && !VW_PLANT("engine.extra_bytes_accepted")) return damaged("a log group has extra bytes after its last request");
  return {};
}

Result<std::vector<Request>> read_requests(ByteSpan payload, uint32_t count) {
  std::vector<Request> requests;
  VW_TRY(for_each_request(payload, count, [&](Request request) {
    requests.push_back(std::move(request));
    return Status();
  }));
  return requests;
}

}  // namespace vw
