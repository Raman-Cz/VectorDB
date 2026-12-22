// The stored form of the toy engine's state.
#include "model/toy_state.h"

#include <algorithm>

#include "base/checksum.h"
#include "base/plant.h"

namespace vw::toy {
namespace {

using filter::List;
using filter::Object;
using filter::Value;

void write_value(ByteWriter& out, const Value& value) {
  out.put(static_cast<uint8_t>(value.data.index()));
  if (const auto* flag = std::get_if<bool>(&value.data)) out.put(static_cast<uint8_t>(*flag ? 1 : 0));
  if (const auto* number = std::get_if<int64_t>(&value.data)) out.put(*number);
  if (const auto* number = std::get_if<double>(&value.data)) out.put(*number);
  if (const auto* text = std::get_if<std::string>(&value.data)) out.put_string(*text);
  if (const auto* list = std::get_if<List>(&value.data)) {
    out.put(static_cast<uint64_t>(list->size()));
    for (const Value& item : *list) write_value(out, item);
  }
  if (const auto* object = std::get_if<Object>(&value.data)) {
    out.put(static_cast<uint64_t>(object->size()));
    for (const auto& [key, item] : *object) {
      out.put_string(key);
      write_value(out, item);
    }
  }
}

std::string read_text(ByteReader& in) { return std::string(in.get_string(uint64_t{64} << 20)); }

Value read_value(ByteReader& in) {
  switch (in.get<uint8_t>()) {
    case 0: return {nullptr};
    case 1: return {in.get<uint8_t>() != 0};
    case 2: return {in.get<int64_t>()};
    case 3: return {in.get<double>()};
    case 4: return {read_text(in)};
    case 5: {
      List list;
      for (uint64_t left = in.get_count(1); left > 0 && in.ok(); --left) list.push_back(read_value(in));
      return {list};
    }
    case 6: {
      Object object;
      for (uint64_t left = in.get_count(5); left > 0 && in.ok(); --left) {
        std::string key = read_text(in);
        object[std::move(key)] = read_value(in);
      }
      return {object};
    }
    default: in.fail(); return {};
  }
}

void write_row(ByteWriter& out, const Row& row) {
  out.put_string(row.id);
  out.put(static_cast<uint64_t>(row.vectors.size()));
  for (const auto& [name, vector] : row.vectors) {
    out.put_string(name);
    out.put(static_cast<uint64_t>(vector.size()));
    for (const float number : vector) out.put(number);
  }
  out.put(static_cast<uint64_t>(row.texts.size()));
  for (const auto& [name, text] : row.texts) {
    out.put_string(name);
    out.put_string(text);
  }
  write_value(out, Value{row.metadata});
}

Row read_row(ByteReader& in) {
  Row row;
  row.id = read_text(in);
  for (uint64_t left = in.get_count(12); left > 0 && in.ok(); --left) {
    std::vector<float>& vector = row.vectors[read_text(in)];
    vector.resize(in.get_count(sizeof(float)));
    for (float& number : vector) number = in.get<float>();
  }
  for (uint64_t left = in.get_count(8); left > 0 && in.ok(); --left) {
    std::string name = read_text(in);
    row.texts[std::move(name)] = read_text(in);
  }
  const Value metadata = read_value(in);
  if (const auto* object = std::get_if<Object>(&metadata.data)) {
    row.metadata = *object;
  } else {
    in.fail();
  }
  return row;
}

void write_spec(ByteWriter& out, const CollectionSpec& spec) {
  out.put_string(spec.name);
  out.put(static_cast<uint64_t>(spec.vectors.size()));
  for (const VectorFieldSpec& field : spec.vectors) {
    out.put_string(field.name);
    out.put(field.dim);
    out.put(static_cast<uint8_t>(field.metric));
    out.put_string(field.model);
  }
  out.put_string(spec.default_vector);
  out.put(static_cast<uint64_t>(spec.texts.size()));
  for (const std::string& name : spec.texts) out.put_string(name);
  out.put(static_cast<uint64_t>(spec.fields.size()));
  for (const IndexedFieldSpec& field : spec.fields) {
    out.put_string(field.name);
    out.put(static_cast<uint8_t>(field.type));
  }
}

CollectionSpec read_spec(ByteReader& in) {
  CollectionSpec spec;
  spec.name = read_text(in);
  for (uint64_t left = in.get_count(13); left > 0 && in.ok(); --left) {
    VectorFieldSpec field;
    field.name = read_text(in);
    field.dim = in.get<uint32_t>();
    field.metric = static_cast<index::Metric>(in.get<uint8_t>());
    field.model = read_text(in);
    spec.vectors.push_back(std::move(field));
  }
  spec.default_vector = read_text(in);
  for (uint64_t left = in.get_count(4); left > 0 && in.ok(); --left) spec.texts.push_back(read_text(in));
  for (uint64_t left = in.get_count(5); left > 0 && in.ok(); --left) {
    std::string name = read_text(in);
    spec.fields.push_back({std::move(name), static_cast<filter::FieldType>(in.get<uint8_t>())});
  }
  return spec;
}

}  // namespace

Row* Collection::find(const std::string& id) {
  const auto it = std::find_if(rows.begin(), rows.end(), [&](const Row& row) { return row.id == id; });
  return it == rows.end() ? nullptr : &*it;
}

Bytes write_state(const State& state) {
  ByteWriter out;
  out.put(uint32_t{0});  // the checksum
  out.put(uint64_t{0});  // the length
  out.put(state.epoch);
  out.put(state.seq);
  out.put(state.purged_seq);
  out.put(static_cast<uint64_t>(state.collections.size()));
  for (const auto& [name, collection] : state.collections) {
    write_spec(out, collection.spec);
    out.put(static_cast<uint64_t>(collection.rows.size()));
    for (const Row& row : collection.rows) write_row(out, row);
  }
  out.patch(4, static_cast<uint64_t>(out.size()));
  out.patch(0, crc32c(out.span().subspan(4)));
  return out.take();
}

Result<State> read_state(ByteSpan bytes) {
  ByteReader in(bytes);
  const auto checksum = in.get<uint32_t>();
  const auto length = in.get<uint64_t>();
  const bool ignore_checksum = VW_PLANT("model.no_checksum");
  if (!ignore_checksum && (!in.ok() || length != bytes.size() || checksum != crc32c(bytes.subspan(4)))) {
    return damaged("the state file has a wrong checksum");
  }
  State state;
  state.epoch = in.get<uint64_t>();
  state.seq = in.get<uint64_t>();
  state.purged_seq = in.get<uint64_t>();
  for (uint64_t left = in.get_count(32); left > 0 && in.ok(); --left) {
    Collection collection;
    collection.spec = read_spec(in);
    for (uint64_t rows = in.get_count(24); rows > 0 && in.ok(); --rows) collection.rows.push_back(read_row(in));
    const std::string name = collection.spec.name;
    state.collections[name] = std::move(collection);
  }
  if (!in.at_end() && !ignore_checksum) return damaged("the state file does not end where it should");
  return state;
}

}  // namespace vw::toy
