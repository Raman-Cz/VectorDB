#include <algorithm>
#include <cmath>

#include "base/check.h"
#include "base/plant.h"
#include "base/utf8.h"
#include "filter/compare.h"
#include "filter/filter.h"
#include "filter/prepared.h"

namespace vw::filter {
namespace {

// Two binary searches over the keys.
constexpr uint64_t kStepsPerLookup = 256;

// The float that equals the integer, if there is one. 2^53 + 1 has none.
std::optional<double> as_exact_float(int64_t number) {
  const auto rounded = static_cast<double>(number);
  return order(number, rounded) == 0 ? std::optional(rounded) : std::nullopt;
}

void write_key(ByteWriter& out, const std::string& key) { out.put_string(key); }
void write_key(ByteWriter& out, int64_t key) { out.put(key); }
void write_key(ByteWriter& out, double key) { out.put(key); }

void read_key(ByteReader& in, std::string& key) { key = in.get_string(kMaxMetadataBytes); }
void read_key(ByteReader& in, int64_t& key) { key = in.get<int64_t>(); }
void read_key(ByteReader& in, double& key) { key = in.get<double>(); }

// build() makes only such keys. -0.0 is stored as 0.0.
bool is_possible(FieldType type, const std::string& key) { return type == FieldType::kString && valid_utf8(key); }
bool is_possible(FieldType type, double key) {
  return type == FieldType::kFloat && std::isfinite(key) && !(key == 0 && std::signbit(key));
}
bool is_possible(FieldType type, int64_t key) {
  if (type == FieldType::kBool) return key == 0 || key == 1;
  return type == FieldType::kInt || (type == FieldType::kFloat && !as_exact_float(key));
}

template <class Table>
Status write_table(ByteWriter& out, const Table& table, const std::function<Status(ByteWriter&)>& drain) {
  out.put(uint64_t{table.keys.size()});
  for (const auto& key : table.keys) {
    write_key(out, key);
    VW_TRY(drain(out));
  }
  for (size_t i = 1; i < table.starts.size(); ++i) {
    out.put(table.starts[i]);
    VW_TRY(drain(out));
  }
  out.put(uint64_t{table.rows.size()});
  for (uint32_t row : table.rows) {
    out.put(row);
    VW_TRY(drain(out));
  }
  return {};
}

uint64_t heap_bytes(const std::vector<std::string>& keys) {
  uint64_t total = 0;
  for (const std::string& key : keys) {
    if (key.capacity() > std::string().capacity()) total += key.capacity() + 1;
  }
  return total;
}

template <class Table>
uint64_t table_bytes(const Table& table) {
  return table.keys.capacity() * sizeof(table.keys[0]) +
         (table.starts.capacity() + table.rows.capacity()) * sizeof(uint32_t);
}

}  // namespace

// Sorts the entries (key, row) and stores each distinct key once.
template <class Key, class Entry>
void FieldIndex::fill(Table<Key>& table, std::vector<Entry>& entries) {
  std::sort(entries.begin(), entries.end());
  uint64_t keys = 0;
  for (size_t i = 0; i < entries.size(); ++i) keys += i == 0 || entries[i - 1].first != entries[i].first ? 1 : 0;
  table.keys.reserve(keys);  // a list that grows takes up to twice the memory
  table.starts.reserve(keys + 1);
  table.rows.reserve(entries.size());
  for (const auto& [key, row] : entries) {
    if (table.keys.empty() || table.keys.back() != key) {
      table.keys.emplace_back(key);
      table.starts.push_back(0);
    }
    table.rows.push_back(row);
    table.starts.back() = static_cast<uint32_t>(table.rows.size());
  }
}

Result<FieldIndex> FieldIndex::build(FieldType type, const std::vector<std::optional<Value>>& values) {
  return build(type, static_cast<uint32_t>(values.size()), [&](uint32_t row) {
    return values[row] ? std::optional(view_of(*values[row])) : std::nullopt;
  });
}

Result<FieldIndex> FieldIndex::build(FieldType type, uint32_t row_count,
                                     const std::function<std::optional<StoredValue>(uint32_t)>& value_of) {
  FieldIndex index;
  index.type_ = type;
  index.row_count_ = row_count;
  index.present_ = Bitmap(index.row_count_);
  index.null_ = Bitmap(index.row_count_);
  std::vector<std::pair<std::string_view, uint32_t>> strings;
  std::vector<std::pair<int64_t, uint32_t>> ints;
  std::vector<std::pair<double, uint32_t>> floats;
  const bool ignore_null = VW_PLANT("filter.index_ignores_null");
  for (uint32_t row = 0; row < index.row_count_; ++row) {
    const std::optional<StoredValue> value = value_of(row);
    if (!value) continue;
    if (!accepts(type, *value)) {
      return damaged("field index: row " + std::to_string(row) + " has a value that is not of type " +
                     field_type_name(type));
    }
    const auto& data = value->data;
    if (std::holds_alternative<std::nullptr_t>(data)) {
      if (!ignore_null) index.null_.set(row);
      continue;
    }
    if (const auto* text = std::get_if<std::string_view>(&data)) {
      strings.emplace_back(*text, row);
    } else if (const auto* flag = std::get_if<bool>(&data)) {
      ints.emplace_back(*flag ? 1 : 0, row);
    } else if (const auto* number = std::get_if<double>(&data)) {
      floats.emplace_back(*number + 0.0, row);  // turns -0.0 into 0.0
    } else if (const auto* integer = std::get_if<int64_t>(&data)) {
      const std::optional<double> same = type == FieldType::kFloat ? as_exact_float(*integer) : std::nullopt;
      if (same) {
        floats.emplace_back(*same, row);
      } else {
        ints.emplace_back(*integer, row);
      }
    }
    index.present_.set(row);
  }
  fill(index.strings_, strings);
  fill(index.ints_, ints);
  fill(index.floats_, floats);
  return index;
}

// Layout: type, row count, null rows (count, rows), then the three tables. A table is its key
// count, the keys, the end of each key's rows, the row count and the rows.
Status FieldIndex::write(ByteWriter& out, const std::function<Status(ByteWriter&)>& drain) const {
  out.put(static_cast<uint8_t>(type_));
  out.put(row_count_);
  out.put(uint64_t{null_.count()});
  null_.for_each([&](uint32_t row) { out.put(row); });
  VW_TRY(write_table(out, strings_, drain));
  VW_TRY(write_table(out, ints_, drain));
  return write_table(out, floats_, drain);
}

void FieldIndex::write(ByteWriter& out) const {
  static_cast<void>(write(out, [](ByteWriter&) { return Status(); }));  // no other error is possible
}

// Marks a row that a table lists. Each row has one value at most.
Status FieldIndex::add_present(uint32_t row) {
  if (row >= row_count_) {
    if (VW_PLANT("filter.index_row_unchecked")) return {};
    return damaged("field index: row number is too high");
  }
  if (present_.test(row) || null_.test(row)) return damaged("field index: a row has two values");
  present_.set(row);
  return {};
}

template <class Key>
Status FieldIndex::read_table(ByteReader& in, Table<Key>& table) {
  const uint64_t key_count = in.get_count(sizeof(uint32_t) * 2);  // the smallest key and its end
  table.keys.reserve(key_count);
  for (uint64_t i = 0; i < key_count; ++i) {
    Key key{};
    read_key(in, key);
    if (!in.ok() || !is_possible(type_, key)) return damaged("field index: bad key");
    if (i > 0 && !(table.keys.back() < key)) return damaged("field index: keys are not in order");
    table.keys.push_back(std::move(key));
  }
  table.starts.reserve(key_count + 1);
  for (uint64_t i = 0; i < key_count; ++i) {
    const uint32_t end = in.get<uint32_t>();
    if (!in.ok() || end <= table.starts.back()) return damaged("field index: a key has no rows");
    table.starts.push_back(end);
  }
  const uint64_t rows = in.get_count(sizeof(uint32_t));
  if (!in.ok() || rows != table.starts.back()) return damaged("field index: wrong number of rows");
  table.rows.reserve(rows);
  for (uint64_t i = 0; i < key_count; ++i) {
    for (uint32_t at = table.starts[i]; at < table.starts[i + 1]; ++at) {
      const uint32_t row = in.get<uint32_t>();
      if (at > table.starts[i] && row <= table.rows.back()) return damaged("field index: rows are not in order");
      VW_TRY(add_present(row));
      table.rows.push_back(row);
    }
  }
  return {};
}

Result<FieldIndex> FieldIndex::read(ByteSpan bytes, FieldType type, uint32_t row_count) {
  ByteReader in(bytes);
  if (in.get<uint8_t>() != static_cast<uint8_t>(type)) return damaged("field index: wrong type");
  if (in.get<uint32_t>() != row_count) return damaged("field index: wrong number of rows");
  FieldIndex index;
  index.type_ = type;
  index.row_count_ = row_count;
  index.present_ = Bitmap(row_count);
  index.null_ = Bitmap(row_count);
  const uint64_t null_rows = in.get_count(sizeof(uint32_t));
  for (uint64_t i = 0, next = 0; i < null_rows; ++i) {
    const uint32_t row = in.get<uint32_t>();
    if (row < next || row >= row_count) return damaged("field index: bad row in the null list");
    index.null_.set(row);
    next = uint64_t{row} + 1;
  }
  VW_TRY(index.read_table(in, index.strings_));
  VW_TRY(index.read_table(in, index.ints_));
  VW_TRY(index.read_table(in, index.floats_));
  if (!in.at_end()) return damaged("field index: too short, or bytes after the end");
  return index;
}

template <class Key, class Wanted>
void FieldIndex::add_rows(const Table<Key>& table, Op op, const Wanted& wanted, Bitmap& out) {
  const auto keys = table.keys.begin();
  const auto keys_end = table.keys.end();
  const auto is_below = [&](const Key& key) { return order(key, wanted) < 0; };
  const auto is_not_above = [&](const Key& key) { return order(key, wanted) <= 0; };
  const auto first_equal = std::partition_point(keys, keys_end, is_below);
  const auto first_above = std::partition_point(first_equal, keys_end, is_not_above);
  auto from = keys;
  auto to = keys_end;
  switch (op) {
    case Op::kLt: to = first_equal; break;
    case Op::kLte: to = first_above; break;
    case Op::kGt: from = first_above; break;
    case Op::kGte: from = first_equal; break;
    default: from = first_equal; to = first_above; break;
  }
  const uint32_t end = table.starts[static_cast<size_t>(to - keys)];
  for (uint32_t at = table.starts[static_cast<size_t>(from - keys)]; at < end; ++at) out.set(table.rows[at]);
}

// Adds the rows whose value is equal to `wanted` or, for an order rule, stands in that order.
void FieldIndex::add_matches(Op op, const Value& wanted, Bitmap& out) const {
  const bool is_order = op == Op::kLt || op == Op::kLte || op == Op::kGt || op == Op::kGte;
  if (std::holds_alternative<std::nullptr_t>(wanted.data)) {
    if (!is_order) out |= null_;
  } else if (const auto* flag = std::get_if<bool>(&wanted.data)) {
    if (!is_order && type_ == FieldType::kBool) add_rows(ints_, op, int64_t{*flag ? 1 : 0}, out);
  } else if (const auto* text = std::get_if<std::string>(&wanted.data)) {
    add_rows(strings_, op, std::string_view(*text), out);
  } else if (type_ == FieldType::kBool) {
    return;  // `ints_` holds true and false here, and no number is equal to them
  } else if (const auto* integer = std::get_if<int64_t>(&wanted.data)) {
    add_rows(ints_, op, *integer, out);
    add_rows(floats_, op, *integer, out);
  } else if (const auto* number = std::get_if<double>(&wanted.data)) {
    add_rows(ints_, op, *number, out);
    add_rows(floats_, op, *number, out);
  }
}

Bitmap FieldIndex::find(const Filter& filter) const {
  const std::function<bool()> never = [] { return false; };
  StopCheck stop(never);
  return find(filter, stop);
}

Bitmap FieldIndex::find(const Filter& filter, StopCheck& stop) const {
  VW_CHECK(filter.children.empty());  // only a rule for a field
  Bitmap out(row_count_);
  if (stop.ask()) return out;
  if (filter.op == Op::kExists) return present_;
  if (filter.op == Op::kContains) return out;  // a declared field never holds a list
  // Each distinct value once: then no row is added twice, and the rows are at most row_count_.
  for (const Value* wanted : distinct_values(filter, stop)) {
    const auto* text = std::get_if<std::string>(&wanted->data);
    if (stop.spend(kStepsPerLookup * (1 + (text == nullptr ? 0 : text->size() / 16)))) return out;
    add_matches(filter.op, *wanted, out);
  }
  if (filter.op == Op::kNe) out.flip();  // also true for rows that lack the field
  return out;
}

uint64_t FieldIndex::memory_bytes() const {
  return table_bytes(strings_) + heap_bytes(strings_.keys) + table_bytes(ints_) + table_bytes(floats_) +
         (present_.words().capacity() + null_.words().capacity()) * sizeof(uint64_t);
}

}  // namespace vw::filter
