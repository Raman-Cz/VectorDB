#include "filter/stored_value.h"

#include <algorithm>
#include <cmath>

#include "base/plant.h"
#include "base/utf8.h"
#include "filter/compare.h"

namespace vw::filter {
namespace {

Status read_entries(ByteSpan bytes, uint32_t level, Object& out);

void write_value(ByteWriter& out, const Value& value);

void write_entries(ByteWriter& out, const Object& object) {
  for (const auto& [key, item] : object) {
    out.put_string(key);
    write_value(out, item);
  }
}

// Writes the content after its length in bytes.
template <class WriteContent>
void write_with_length(ByteWriter& out, Tag tag, const WriteContent& write_content) {
  out.put(static_cast<uint8_t>(tag));
  const size_t at = out.size();
  out.put(uint32_t{0});
  write_content();
  out.patch(at, static_cast<uint32_t>(out.size() - at - sizeof(uint32_t)));
}

void write_value(ByteWriter& out, const Value& value) {
  const auto put_tag = [&](Tag tag) { out.put(static_cast<uint8_t>(tag)); };
  std::visit(
      [&](const auto& x) {
        using X = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<X, std::nullptr_t>) {
          put_tag(Tag::kNull);
        } else if constexpr (std::is_same_v<X, bool>) {
          put_tag(x ? Tag::kTrue : Tag::kFalse);
        } else if constexpr (std::is_same_v<X, int64_t>) {
          put_tag(Tag::kInt);
          out.put(x);
        } else if constexpr (std::is_same_v<X, double>) {
          put_tag(Tag::kFloat);
          out.put(x);
        } else if constexpr (std::is_same_v<X, std::string>) {
          put_tag(Tag::kString);
          out.put_string(x);
        } else if constexpr (std::is_same_v<X, List>) {
          write_with_length(out, Tag::kList, [&] {
            for (const Value& item : x) write_value(out, item);
          });
        } else {
          write_with_length(out, Tag::kObject, [&] { write_entries(out, x); });
        }
      },
      value.data);
}

ByteSpan read_content(ByteReader& in) { return in.get_bytes(in.get<uint32_t>()); }

// Turns a stored value into a Value and checks everything that write_object guarantees.
Status copy_checked(const StoredValue& stored, uint32_t level, Value& out) {
  if (const auto* text = std::get_if<std::string_view>(&stored.data)) {
    if (!valid_utf8(*text)) return damaged("metadata: a string is not valid UTF-8");
    out.data = std::string(*text);
  } else if (const auto* number = std::get_if<double>(&stored.data)) {
    if (!std::isfinite(*number)) return damaged("metadata: a number is not finite");
    out.data = *number;
  } else if (const auto* list = std::get_if<StoredList>(&stored.data)) {
    if (level > kMaxDepth) return damaged("metadata: too many levels");
    List items;
    ByteReader in(list->bytes);
    while (!in.at_end()) {
      const StoredValue item = read_value(in);
      if (!in.ok()) return damaged("metadata: bad value in a list");
      VW_TRY(copy_checked(item, level + 1, items.emplace_back()));
    }
    out.data = std::move(items);
  } else if (const auto* object = std::get_if<StoredObject>(&stored.data)) {
    if (level > kMaxDepth) return damaged("metadata: too many levels");
    Object entries;
    VW_TRY(read_entries(object->bytes, level, entries));
    out.data = std::move(entries);
  } else if (const auto* flag = std::get_if<bool>(&stored.data)) {
    out.data = *flag;
  } else if (const auto* integer = std::get_if<int64_t>(&stored.data)) {
    out.data = *integer;
  }
  return {};
}

Status read_entries(ByteSpan bytes, uint32_t level, Object& out) {
  ByteReader in(bytes);
  while (!in.at_end()) {
    const std::string_view key = read_key(in);
    const StoredValue stored = read_value(in);
    if (!in.ok()) return damaged("metadata: bad entry");
    if (!valid_utf8(key)) return damaged("metadata: a key is not valid UTF-8");
    if (!out.empty() && key <= std::prev(out.end())->first) return damaged("metadata: keys are not in order");
    VW_TRY(copy_checked(stored, level + 1, out.emplace_hint(out.end(), key, Value{})->second));
  }
  return {};
}

}  // namespace

void write_object(ByteWriter& out, const Object& object) { write_entries(out, object); }

Result<Object> read_object(ByteSpan bytes) {
  if (bytes.size() > kMaxMetadataBytes) return damaged("metadata: above 1 MiB");
  Object object;
  VW_TRY(read_entries(bytes, 1, object));
  return object;
}

std::string_view read_key(ByteReader& in) { return as_text(read_content(in)); }

std::optional<StoredValue> find_value(ByteSpan object, std::string_view key, uint32_t& at) {
  ByteReader in(object.subspan(at));
  while (!in.at_end()) {
    at = static_cast<uint32_t>(object.size() - in.remaining());
    const std::string_view next = read_key(in);
    if (next > key) return std::nullopt;  // the keys are sorted
    const StoredValue value = read_value(in);
    if (!in.ok()) return std::nullopt;
    if (next == key) return value;
  }
  at = static_cast<uint32_t>(object.size());
  return std::nullopt;
}

void FieldFinder::look_for(const std::string& name) {
  const bool rises = name >= name_;
  if (!rises && !VW_PLANT("filter.finder_never_goes_back")) std::ranges::fill(next_entry_, 0);
  name_ = name;
}

StoredValue view_of(const Value& value) {
  if (std::holds_alternative<List>(value.data)) return {StoredList{}};
  if (std::holds_alternative<Object>(value.data)) return {StoredObject{}};
  if (const auto* text = std::get_if<std::string>(&value.data)) return {std::string_view(*text)};
  if (const auto* flag = std::get_if<bool>(&value.data)) return {*flag};
  if (const auto* integer = std::get_if<int64_t>(&value.data)) return {*integer};
  if (const auto* number = std::get_if<double>(&value.data)) return {*number};
  return {nullptr};
}

bool accepts(FieldType type, const StoredValue& value) {
  if (std::holds_alternative<std::nullptr_t>(value.data)) return true;
  const bool is_integer = std::holds_alternative<int64_t>(value.data);
  switch (type) {
    case FieldType::kString: return std::holds_alternative<std::string_view>(value.data);
    case FieldType::kInt: return is_integer;
    case FieldType::kFloat: return is_integer || std::holds_alternative<double>(value.data);
    case FieldType::kBool: return std::holds_alternative<bool>(value.data);
  }
  return false;
}

StoredValue read_value(ByteReader& in) {
  switch (static_cast<Tag>(in.get<uint8_t>())) {
    case Tag::kNull: return {nullptr};
    case Tag::kFalse: return {false};
    case Tag::kTrue: return {true};
    case Tag::kInt: return {in.get<int64_t>()};
    case Tag::kFloat: return {in.get<double>()};
    case Tag::kString: return {as_text(read_content(in))};
    case Tag::kList: return {StoredList{read_content(in)}};
    case Tag::kObject: return {StoredObject{read_content(in)}};
  }
  in.fail();
  return {};
}

int total_order(const StoredValue& a, const Value& b) {
  if (const int kinds = kind_order(a.data) - kind_order(b.data); kinds != 0) return kinds;
  if (const auto* stored = std::get_if<StoredList>(&a.data)) {
    ByteReader in(stored->bytes);
    for (const Value& item : std::get<List>(b.data)) {
      if (in.at_end()) return -1;
      const StoredValue next = read_value(in);
      if (!in.ok()) return -1;
      if (const int items = total_order(next, item); items != 0) return items;
    }
    return in.at_end() ? 0 : 1;
  }
  if (const auto* stored = std::get_if<StoredObject>(&a.data)) {
    ByteReader in(stored->bytes);
    for (const auto& [wanted_key, item] : std::get<Object>(b.data)) {
      if (in.at_end()) return -1;
      const std::string_view key = read_key(in);
      const StoredValue next = read_value(in);
      if (!in.ok()) return -1;
      if (const int keys = key.compare(wanted_key); keys != 0) return keys;
      if (const int values = total_order(next, item); values != 0) return values;
    }
    return in.at_end() ? 0 : 1;
  }
  return std::visit([](const auto& x, const auto& y) { return total_order_single(x, y); }, a.data, b.data);
}

std::optional<int> compare(const StoredValue& a, const Value& b) {
  return std::visit([](const auto& x, const auto& y) { return order_of(x, y); }, a.data, b.data);
}

}  // namespace vw::filter
