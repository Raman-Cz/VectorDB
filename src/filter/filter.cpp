#include "filter/filter.h"

#include <algorithm>
#include <set>

#include "base/check.h"
#include "base/plant.h"
#include "filter/check.h"
#include "filter/stored_value.h"

namespace vw::filter {
namespace {

struct Counts {
  uint32_t parts = 0;
  uint64_t values = 0;
};

Status check_shape(const Filter& filter) {
  const size_t values = filter.values.size();
  const size_t children = filter.children.size();
  switch (filter.op) {
    case Op::kAnd:
    case Op::kOr:
      if (children == 0) return invalid("an 'and' or 'or' needs at least one filter");
      break;
    case Op::kNot:
      if (children != 1) return invalid("a 'not' needs exactly one filter");
      break;
    case Op::kIn:
      if (values == 0) return invalid("an 'in' needs at least one value");
      break;
    case Op::kExists:
      if (values != 0) return invalid("an 'exists' has no value");
      break;
    case Op::kEq:
    case Op::kNe:
    case Op::kLt:
    case Op::kLte:
    case Op::kGt:
    case Op::kGte:
    case Op::kContains:
      if (values != 1) return invalid("a comparison needs exactly one value");
      break;
    default: return invalid("unknown filter");
  }
  const bool is_group = filter.op == Op::kAnd || filter.op == Op::kOr || filter.op == Op::kNot;
  if (is_group && (values != 0 || !filter.field.empty())) {
    return invalid("'and', 'or' and 'not' have no field or value");
  }
  if (!is_group && children != 0) return invalid("a rule for a field has no filters inside");
  return {};
}

Status check_part(const Filter& filter, uint32_t level, Counts& counts) {
  if (level > kMaxDepth) return {Code::kTooLarge, "a filter has more than 16 levels"};
  if (++counts.parts > kMaxFilterParts) return {Code::kTooLarge, "a filter has more than 1,024 parts"};
  VW_TRY(check_shape(filter));
  if (!is_utf8(filter.field)) return invalid("a field name in a filter is not valid UTF-8");
  for (const Value& value : filter.values) {
    // A value of a field has level 2 in the metadata, so a deeper one could never be equal.
    VW_TRY(check_value(value, 2, counts.values).with_context("filter"));
    if (counts.values > kMaxFilterValues) return {Code::kTooLarge, "a filter has more than 10,000 values"};
  }
  for (const Filter& child : filter.children) VW_TRY(check_part(child, level + 1, counts));
  return {};
}

void collect_fields(const Filter& filter, std::set<std::string>& fields) {
  if (filter.children.empty()) fields.insert(filter.field);
  for (const Filter& child : filter.children) collect_fields(child, fields);
}

bool is_null(const Value& value) { return std::holds_alternative<std::nullptr_t>(value.data); }
bool is_null(const StoredValue& value) { return std::holds_alternative<std::nullptr_t>(value.data); }

bool has_item(const Value& value, const Value& wanted) {
  const auto* list = std::get_if<List>(&value.data);
  return list != nullptr &&
         std::any_of(list->begin(), list->end(), [&](const Value& item) { return equal(item, wanted); });
}
bool has_item(const StoredValue& value, const Value& wanted) {
  const auto* list = std::get_if<StoredList>(&value.data);
  if (list == nullptr) return false;
  ByteReader in(list->bytes);
  while (!in.at_end() && in.ok()) {
    if (equal(read_value(in), wanted) && in.ok()) return true;
  }
  return false;
}

// One rule for one field, as in the table of API.md section 6. `value` is null if the row lacks
// the field. AnyValue is Value or StoredValue.
template <class AnyValue>
bool rule_holds(const Filter& rule, const AnyValue* value) {
  VW_CHECK(rule.op == Op::kExists || !rule.values.empty());
  if (value == nullptr) return rule.op == Op::kNe && !VW_PLANT("filter.ne_missing");
  const auto equals = [&](const Value& wanted) { return equal(*value, wanted); };
  switch (rule.op) {
    case Op::kEq: return equals(rule.values.front());
    case Op::kNe: return !equals(rule.values.front());
    case Op::kIn: return std::any_of(rule.values.begin(), rule.values.end(), equals);
    case Op::kExists: return !is_null(*value) || VW_PLANT("filter.null_exists");
    case Op::kContains: return has_item(*value, rule.values.front());
    default: break;
  }
  const std::optional<int> order = compare(*value, rule.values.front());
  if (!order) return false;
  switch (rule.op) {
    case Op::kLt: return *order < 0;
    case Op::kLte: return *order <= 0;
    case Op::kGt: return *order > 0;
    default: return *order >= 0;
  }
}

// `check` answers for one rule with a field. Each filter is true or false; there is no third value.
template <class Check>
bool evaluate(const Filter& filter, const Check& check) {
  const auto holds = [&](const Filter& child) { return evaluate(child, check); };
  switch (filter.op) {
    case Op::kAnd: return std::all_of(filter.children.begin(), filter.children.end(), holds);
    case Op::kOr: return std::any_of(filter.children.begin(), filter.children.end(), holds);
    case Op::kNot: VW_CHECK(filter.children.size() == 1); return !holds(filter.children.front());
    default: return check(filter);
  }
}

}  // namespace

Status check_filter(const Filter& filter) {
  Counts counts;
  return check_part(filter, 1, counts);
}

std::vector<std::string> fields_of(const Filter& filter) {
  std::set<std::string> fields;
  collect_fields(filter, fields);
  return {fields.begin(), fields.end()};
}

bool matches(const Filter& filter, const Object& metadata) {
  return evaluate(filter, [&](const Filter& rule) {
    const auto entry = metadata.find(rule.field);
    return rule_holds(rule, entry == metadata.end() ? nullptr : &entry->second);
  });
}

bool matches_stored(const Filter& filter, ByteSpan metadata) {
  return evaluate(filter, [&](const Filter& rule) {
    const std::optional<StoredValue> value = find_field(metadata, rule.field);
    return rule_holds(rule, value ? &*value : nullptr);
  });
}

}  // namespace vw::filter
