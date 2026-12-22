#include "filter/stored_value.h"

#include <algorithm>
#include <cmath>

#include "filter/check.h"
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
    if (!is_utf8(*text)) return damaged("metadata: a string is not valid UTF-8");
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
    if (!is_utf8(key)) return damaged("metadata: a key is not valid UTF-8");
    if (!out.empty() && key <= std::prev(out.end())->first) return damaged("metadata: keys are not in order");
    VW_TRY(copy_checked(stored, level + 1, out.emplace_hint(out.end(), key, Value{})->second));
  }
  return {};
}

}  // namespace

bool is_utf8(std::string_view text) {
  for (size_t at = 0; at < text.size();) {
    const auto first = static_cast<uint8_t>(text[at]);
    if (first < 0x80) {
      ++at;
      continue;
    }
    if (first < 0xC2 || first > 0xF4) return false;
    const size_t size = first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
    if (size > text.size() - at) return false;
    // The second byte has a smaller range after four first bytes. This excludes overlong forms,
    // surrogates and numbers above U+10FFFF.
    const auto second = static_cast<uint8_t>(text[at + 1]);
    const uint8_t low = first == 0xE0 ? 0xA0 : first == 0xF0 ? 0x90 : 0x80;
    const uint8_t high = first == 0xED ? 0x9F : first == 0xF4 ? 0x8F : 0xBF;
    if (second < low || second > high) return false;
    for (size_t i = 2; i < size; ++i) {
      if ((static_cast<uint8_t>(text[at + i]) & 0xC0) != 0x80) return false;
    }
    at += size;
  }
  return true;
}

void write_object(ByteWriter& out, const Object& object) { write_entries(out, object); }

Result<Object> read_object(ByteSpan bytes) {
  if (bytes.size() > kMaxMetadataBytes) return damaged("metadata: above 1 MiB");
  Object object;
  VW_TRY(read_entries(bytes, 1, object));
  return object;
}

std::string_view read_key(ByteReader& in) { return as_text(read_content(in)); }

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

std::optional<StoredValue> find_field(ByteSpan object, std::string_view field) {
  ByteReader in(object);
  while (!in.at_end() && in.ok()) {
    const std::string_view key = read_key(in);
    const StoredValue value = read_value(in);
    if (!in.ok() || key > field) return std::nullopt;  // keys are sorted, so the field is missing
    if (key == field) return value;
  }
  return std::nullopt;
}

bool equal(const StoredValue& a, const Value& b) {
  if (const auto* stored = std::get_if<StoredList>(&a.data)) {
    const auto* list = std::get_if<List>(&b.data);
    if (list == nullptr) return false;
    ByteReader in(stored->bytes);
    const bool same = std::all_of(list->begin(), list->end(), [&](const Value& item) {
      const StoredValue next = read_value(in);
      return in.ok() && equal(next, item);
    });
    return same && in.at_end();
  }
  if (const auto* stored = std::get_if<StoredObject>(&a.data)) {
    const auto* object = std::get_if<Object>(&b.data);
    if (object == nullptr) return false;
    ByteReader in(stored->bytes);
    const bool same = std::all_of(object->begin(), object->end(), [&](const auto& entry) {
      const std::string_view key = read_key(in);
      const StoredValue next = read_value(in);
      return in.ok() && key == entry.first && equal(next, entry.second);
    });
    return same && in.at_end();
  }
  return std::visit([](const auto& x, const auto& y) { return equal_single(x, y); }, a.data, b.data);
}

std::optional<int> compare(const StoredValue& a, const Value& b) {
  return std::visit([](const auto& x, const auto& y) { return order_of(x, y); }, a.data, b.data);
}

}  // namespace vw::filter
