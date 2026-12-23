// The rules for metadata and filters, written only from docs/API.md sections 6 and 8.
// Slow and simple on purpose: it is the second opinion that the engine is compared with. Keep it so:
// change it only from the text of the document. The names differ from the ones of src/filter, so that
// no call here can reach the code that it checks.
#pragma once

#include <cmath>
#include <string>

#include "base/utf8.h"
#include "filter/filter.h"

namespace vw::fuzz::rules {

using filter::Filter;
using filter::List;
using filter::Object;
using filter::Op;
using filter::Value;

template <class T>
const T* as(const Value& value) {
  return std::get_if<T>(&value.data);
}
inline bool is_number(const Value& value) { return as<int64_t>(value) != nullptr || as<double>(value) != nullptr; }

// -1, 0 or 1. A float is mantissa * 2^exponent with a mantissa of 53 bits. So both sides become
// integers of at most 127 bits, and nothing is rounded.
inline int order(int64_t integer, double number) {
  int exponent = 0;
  const auto mantissa = static_cast<int64_t>(std::ldexp(std::frexp(number, &exponent), 53));
  exponent -= 53;
  __extension__ typedef __int128 Wide;
  Wide left = integer;
  Wide right = mantissa;
  if (mantissa != 0 && exponent > 64) {
    left = 0;  // larger than every integer, so only the sign counts
  } else if (exponent >= 0) {
    right *= Wide{1} << (mantissa == 0 ? 0 : exponent);
  } else if (exponent < -63) {
    if (integer != 0) right = 0;  // between -1 and 1
  } else {
    left *= Wide{1} << -exponent;
  }
  return left < right ? -1 : (left > right ? 1 : 0);
}
inline int order_of_numbers(const Value& a, const Value& b) {
  const auto* a_integer = as<int64_t>(a);
  const auto* b_integer = as<int64_t>(b);
  if (a_integer != nullptr && b_integer != nullptr) return *a_integer < *b_integer ? -1 : (*a_integer > *b_integer ? 1 : 0);
  if (a_integer != nullptr) return order(*a_integer, *as<double>(b));
  if (b_integer != nullptr) return -order(*b_integer, *as<double>(a));
  return *as<double>(a) < *as<double>(b) ? -1 : (*as<double>(a) > *as<double>(b) ? 1 : 0);
}

inline bool same_value(const Value& a, const Value& b) {
  if (is_number(a) && is_number(b)) return order_of_numbers(a, b) == 0;
  if (a.data.index() != b.data.index()) return false;
  if (const auto* flag = as<bool>(a)) return *flag == *as<bool>(b);
  if (const auto* text = as<std::string>(a)) return *text == *as<std::string>(b);
  if (const auto* list = as<List>(a)) {
    const List& other = *as<List>(b);
    if (list->size() != other.size()) return false;
    for (size_t i = 0; i < other.size(); ++i) {
      if (!same_value((*list)[i], other[i])) return false;
    }
  }
  if (const auto* object = as<Object>(a)) {
    const Object& other = *as<Object>(b);
    if (object->size() != other.size()) return false;
    for (const auto& [key, value] : *object) {
      const auto same = other.find(key);
      if (same == other.end() || !same_value(value, same->second)) return false;
    }
  }
  return true;
}

inline bool order_holds(Op op, const Value& stored, const Value& wanted) {
  int result = 0;
  if (is_number(stored) && is_number(wanted)) {
    result = order_of_numbers(stored, wanted);
  } else if (as<std::string>(stored) != nullptr && as<std::string>(wanted) != nullptr) {
    result = as<std::string>(stored)->compare(*as<std::string>(wanted));  // by unsigned bytes
  } else {
    return false;
  }
  if (op == Op::kLt) return result < 0;
  if (op == Op::kLte) return result <= 0;
  if (op == Op::kGt) return result > 0;
  return result >= 0;
}

inline bool passes(const Filter& rule, const Object& row) {
  if (rule.op == Op::kNot) return !passes(rule.children[0], row);
  if (rule.op == Op::kAnd || rule.op == Op::kOr) {
    for (const Filter& child : rule.children) {
      if (passes(child, row) == (rule.op == Op::kOr)) return rule.op == Op::kOr;
    }
    return rule.op == Op::kAnd;
  }
  const auto found = row.find(rule.field);
  const Value* stored = found == row.end() ? nullptr : &found->second;
  if (rule.op == Op::kNe) return stored == nullptr || !same_value(*stored, rule.values[0]);
  if (stored == nullptr) return false;
  if (rule.op == Op::kExists) return as<std::nullptr_t>(*stored) == nullptr;
  if (rule.op == Op::kEq) return same_value(*stored, rule.values[0]);
  if (rule.op == Op::kIn) {
    for (const Value& wanted : rule.values) {
      if (same_value(*stored, wanted)) return true;
    }
    return false;
  }
  if (rule.op == Op::kContains) {
    const auto* list = as<List>(*stored);
    for (size_t i = 0; list != nullptr && i < list->size(); ++i) {
      if (same_value((*list)[i], rule.values[0])) return true;
    }
    return false;
  }
  return order_holds(rule.op, *stored, rule.values[0]);
}

// A declared field takes its own type and null, and a float field also an integer.
inline bool fits(filter::FieldType type, const Value& value) {
  if (as<std::nullptr_t>(value) != nullptr) return true;
  if (type == filter::FieldType::kString) return as<std::string>(value) != nullptr;
  if (type == filter::FieldType::kBool) return as<bool>(value) != nullptr;
  return as<int64_t>(value) != nullptr || (type == filter::FieldType::kFloat && as<double>(value) != nullptr);
}

// --- What is allowed. `level` is the level of the lists and objects around the value. ---
inline bool allowed(const Object& object, uint32_t level);
inline bool allowed(const Value& value, uint32_t level) {
  if (const auto* number = as<double>(value)) return std::isfinite(*number);
  if (const auto* text = as<std::string>(value)) return valid_utf8(*text);
  if (const auto* object = as<Object>(value)) return allowed(*object, level + 1);
  const auto* list = as<List>(value);
  if (list == nullptr) return true;
  for (const Value& item : *list) {
    if (!allowed(item, level + 1)) return false;
  }
  return level + 1 <= 16;
}
inline bool allowed(const Object& object, uint32_t level) {
  for (const auto& [key, value] : object) {
    if (!valid_utf8(key) || !allowed(value, level)) return false;
  }
  return level <= 16;
}

// One value counts 1, and each item inside it counts 1 more.
inline uint64_t count_values(const Value& value) {
  uint64_t count = 1;
  if (const auto* list = as<List>(value)) {
    for (const Value& item : *list) count += count_values(item);
  }
  if (const auto* object = as<Object>(value)) {
    for (const auto& [key, item] : *object) count += count_values(item);
  }
  return count;
}
struct FilterSize {
  uint64_t parts = 0;
  uint64_t values = 0;
};
inline bool part_allowed(const Filter& rule, uint32_t level, FilterSize& size) {
  ++size.parts;
  for (const Value& value : rule.values) {
    if (!allowed(value, 1)) return false;  // as deep as in the metadata of a row
    size.values += count_values(value);
  }
  for (const Filter& child : rule.children) {
    if (!part_allowed(child, level + 1, size)) return false;
  }
  if (level > 16 || !valid_utf8(rule.field)) return false;
  const size_t values = rule.values.size();
  const size_t children = rule.children.size();
  if (rule.op == Op::kNot) return children == 1 && values == 0 && rule.field.empty();
  if (rule.op == Op::kAnd || rule.op == Op::kOr) return children > 0 && values == 0 && rule.field.empty();
  if (rule.op == Op::kIn) return children == 0 && values > 0;
  return children == 0 && values == (rule.op == Op::kExists ? 0 : 1);
}
inline bool allowed(const Filter& rule) {
  FilterSize size;
  return part_allowed(rule, 1, size) && size.parts <= 1024 && size.values <= 10'000;
}

}  // namespace vw::fuzz::rules
