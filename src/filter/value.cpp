#include <algorithm>
#include <cmath>

#include "base/utf8.h"
#include "filter/check.h"
#include "filter/compare.h"
#include "filter/filter.h"

namespace vw::filter {

bool equal(const Value& a, const Value& b) {
  return std::visit(
      [](const auto& x, const auto& y) {
        using X = std::decay_t<decltype(x)>;
        using Y = std::decay_t<decltype(y)>;
        if constexpr (std::is_same_v<X, List> && std::is_same_v<Y, List>) {
          return std::equal(x.begin(), x.end(), y.begin(), y.end(), equal);
        } else if constexpr (std::is_same_v<X, Object> && std::is_same_v<Y, Object>) {
          return std::equal(x.begin(), x.end(), y.begin(), y.end(), [](const auto& left, const auto& right) {
            return left.first == right.first && equal(left.second, right.second);
          });
        } else {
          return equal_single(x, y);
        }
      },
      a.data, b.data);
}

int total_order(const Value& a, const Value& b) {
  if (const int kinds = kind_order(a.data) - kind_order(b.data); kinds != 0) return kinds;
  if (const auto* list = std::get_if<List>(&a.data)) {
    const List& other = std::get<List>(b.data);
    for (size_t i = 0; i < list->size() && i < other.size(); ++i) {
      if (const int items = total_order((*list)[i], other[i]); items != 0) return items;
    }
    return order(static_cast<int64_t>(list->size()), static_cast<int64_t>(other.size()));
  }
  if (const auto* object = std::get_if<Object>(&a.data)) {
    const Object& other = std::get<Object>(b.data);
    auto right = other.begin();
    for (const auto& [key, value] : *object) {
      if (right == other.end()) return 1;
      if (const int keys = key.compare(right->first); keys != 0) return keys;
      if (const int values = total_order(value, right->second); values != 0) return values;
      ++right;
    }
    return right == other.end() ? 0 : -1;
  }
  return std::visit([](const auto& x, const auto& y) { return total_order_single(x, y); }, a.data, b.data);
}

std::optional<int> compare(const Value& a, const Value& b) {
  return std::visit([](const auto& x, const auto& y) { return order_of(x, y); }, a.data, b.data);
}

Status check_value(const Value& value, uint32_t level, uint64_t& count) {
  ++count;
  if (const auto* number = std::get_if<double>(&value.data)) {
    if (!std::isfinite(*number)) return invalid("a number is infinite or not a number");
  } else if (const auto* text = std::get_if<std::string>(&value.data)) {
    if (!valid_utf8(*text)) return invalid("a string is not valid UTF-8");
  } else if (const auto* list = std::get_if<List>(&value.data)) {
    if (level > kMaxDepth) return {Code::kTooLarge, "more than 16 levels of lists and objects"};
    for (const Value& item : *list) VW_TRY(check_value(item, level + 1, count));
  } else if (const auto* object = std::get_if<Object>(&value.data)) {
    if (level > kMaxDepth) return {Code::kTooLarge, "more than 16 levels of lists and objects"};
    for (const auto& [key, item] : *object) {
      if (!valid_utf8(key)) return invalid("a key is not valid UTF-8");
      VW_TRY(check_value(item, level + 1, count));
    }
  }
  return {};
}

std::string quoted(std::string_view name) {
  const std::string_view start = utf8_prefix(name, 64);
  return "'" + std::string(start) + (start.size() < name.size() ? "...'" : "'");
}

Status check_metadata(const Object& metadata) {
  uint64_t count = 0;
  for (const auto& [key, item] : metadata) {
    if (!valid_utf8(key)) return invalid("a metadata key is not valid UTF-8");
    const Status status = check_value(item, 2, count);
    if (!status.ok()) return status.with_context("metadata " + quoted(key));
  }
  ByteWriter stored;
  write_object(stored, metadata);
  if (stored.size() > kMaxMetadataBytes) return {Code::kTooLarge, "metadata of one row is above 1 MiB"};
  return {};
}

const char* field_type_name(FieldType type) {
  switch (type) {
    case FieldType::kString: return "string";
    case FieldType::kInt: return "int";
    case FieldType::kFloat: return "float";
    case FieldType::kBool: return "bool";
  }
  return "unknown";
}

bool accepts(FieldType type, const Value& value) {
  if (std::holds_alternative<std::nullptr_t>(value.data)) return true;
  switch (type) {
    case FieldType::kString: return std::holds_alternative<std::string>(value.data);
    case FieldType::kInt: return std::holds_alternative<int64_t>(value.data);
    case FieldType::kFloat:
      return std::holds_alternative<double>(value.data) || std::holds_alternative<int64_t>(value.data);
    case FieldType::kBool: return std::holds_alternative<bool>(value.data);
  }
  return false;
}

}  // namespace vw::filter
