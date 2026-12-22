#include "filter/filter.h"

#include <algorithm>
#include <set>

#include "base/check.h"
#include "base/plant.h"
#include "base/utf8.h"
#include "filter/check.h"
#include "filter/compare.h"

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
  if (!valid_utf8(filter.field)) return invalid("a field name in a filter is not valid UTF-8");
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

// One rule for one field, as in the table of API.md section 6. `value` is null if the row lacks
// the field.
bool rule_holds(const Filter& rule, const Value* value) {
  VW_CHECK(rule.op == Op::kExists || !rule.values.empty());
  if (value == nullptr) return rule.op == Op::kNe && !VW_PLANT("filter.ne_missing");
  const auto is_equal = [&](const Value& wanted) { return equal(*value, wanted); };
  switch (rule.op) {
    case Op::kEq: return is_equal(rule.values.front());
    case Op::kNe: return !is_equal(rule.values.front());
    case Op::kIn: return std::any_of(rule.values.begin(), rule.values.end(), is_equal);
    case Op::kExists: return !std::holds_alternative<std::nullptr_t>(value->data) || VW_PLANT("filter.null_exists");
    case Op::kContains: {
      const auto* list = std::get_if<List>(&value->data);
      return list != nullptr && std::any_of(list->begin(), list->end(), [&](const Value& item) {
        return equal(item, rule.values.front());
      });
    }
    default: break;
  }
  const std::optional<int> order = compare(*value, rule.values.front());
  return order && order_holds(rule.op, *order);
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

// Each filter is true or false. There is no third value.
bool matches(const Filter& filter, const Object& metadata) {
  const auto holds = [&](const Filter& child) { return matches(child, metadata); };
  switch (filter.op) {
    case Op::kAnd: return std::all_of(filter.children.begin(), filter.children.end(), holds);
    case Op::kOr: return std::any_of(filter.children.begin(), filter.children.end(), holds);
    case Op::kNot: VW_CHECK(filter.children.size() == 1); return !holds(filter.children.front());
    default: break;
  }
  const auto entry = metadata.find(filter.field);
  return rule_holds(filter, entry == metadata.end() ? nullptr : &entry->second);
}

}  // namespace vw::filter
