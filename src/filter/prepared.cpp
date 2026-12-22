#include "filter/prepared.h"

#include <algorithm>

#include "base/check.h"
#include "filter/compare.h"

namespace vw::filter {
namespace {

constexpr uint64_t kStepsPerRule = 16;

// How many bytes a comparison with this value can read at most.
uint64_t size_of(const StoredValue& value) {
  if (const auto* text = std::get_if<std::string_view>(&value.data)) return text->size();
  if (const auto* list = std::get_if<StoredList>(&value.data)) return list->bytes.size();
  if (const auto* object = std::get_if<StoredObject>(&value.data)) return object->bytes.size();
  return 0;
}

bool has_item(const StoredValue& value, const Value& wanted, StopCheck& stop) {
  const auto* list = std::get_if<StoredList>(&value.data);
  if (list == nullptr) return false;
  ByteReader in(list->bytes);
  while (!in.at_end() && in.ok()) {
    const StoredValue item = read_value(in);
    if (stop.spend(1 + size_of(item))) return false;
    if (in.ok() && total_order(item, wanted) == 0) return true;
  }
  return false;
}

}  // namespace

std::vector<const Value*> distinct_values(const Filter& filter, StopCheck& stop) {
  std::vector<const Value*> values;
  values.reserve(filter.values.size());
  uint64_t bytes = 0;
  for (const Value& value : filter.values) {
    values.push_back(&value);
    if (const auto* text = std::get_if<std::string>(&value.data)) bytes += text->size();
  }
  if (VW_PLANT("filter.in_not_sorted")) return values;
  sort_distinct(values, bytes, [](const Value* a, const Value* b) { return total_order(*a, *b); }, stop);
  return values;
}

PreparedFilter::PreparedFilter(const Filter& filter, StopCheck& stop) {
  collect_fields(filter);
  uint64_t bytes = 0;
  for (const std::string_view field : fields_) bytes += field.size();
  sort_distinct(fields_, bytes, [](std::string_view a, std::string_view b) { return a.compare(b); }, stop);
  if (stop.stopped()) return;
  found_.resize(fields_.size());
  root_ = prepare(filter, stop);
}

void PreparedFilter::collect_fields(const Filter& filter) {
  if (filter.children.empty()) fields_.push_back(filter.field);
  for (const Filter& child : filter.children) collect_fields(child);
}

PreparedFilter::Node PreparedFilter::prepare(const Filter& filter, StopCheck& stop) const {
  Node node;
  node.filter = &filter;
  if (filter.op == Op::kAnd || filter.op == Op::kOr || filter.op == Op::kNot) {
    VW_CHECK(filter.op != Op::kNot || filter.children.size() == 1);
    for (const Filter& child : filter.children) node.children.push_back(prepare(child, stop));
    return node;
  }
  VW_CHECK(filter.op == Op::kExists || !filter.values.empty());
  const auto field = std::lower_bound(fields_.begin(), fields_.end(), std::string_view(filter.field));
  node.field = static_cast<size_t>(field - fields_.begin());
  if (filter.op == Op::kIn) node.values = distinct_values(filter, stop);
  return node;
}

// Reads the entries of the row once. The entries and fields_ have the same order.
void PreparedFilter::find_fields(ByteSpan metadata) {
  std::fill(found_.begin(), found_.end(), std::nullopt);
  ByteReader in(metadata);
  for (size_t next = 0; next < fields_.size() && !in.at_end();) {
    const std::string_view key = read_key(in);
    const StoredValue value = read_value(in);
    if (!in.ok()) return;
    while (next < fields_.size() && fields_[next] < key) ++next;
    if (next < fields_.size() && fields_[next] == key) found_[next++] = value;
  }
}

bool PreparedFilter::matches(ByteSpan metadata, StopCheck& stop) {
  if (stop.spend(kStepsPerRule + metadata.size())) return false;
  find_fields(metadata);
  return holds(root_, stop);
}

bool PreparedFilter::holds(const Node& node, StopCheck& stop) const {
  const auto child_holds = [&](const Node& child) { return holds(child, stop); };
  switch (node.filter->op) {
    case Op::kAnd: return std::all_of(node.children.begin(), node.children.end(), child_holds);
    case Op::kOr: return std::any_of(node.children.begin(), node.children.end(), child_holds);
    case Op::kNot: return !child_holds(node.children.front());
    default: return rule_holds(node, stop);
  }
}

bool PreparedFilter::rule_holds(const Node& rule, StopCheck& stop) const {
  const Op op = rule.filter->op;
  const std::optional<StoredValue>& value = found_[rule.field];
  if (stop.spend(kStepsPerRule + (value ? size_of(*value) : 0))) return false;
  if (!value) return op == Op::kNe;
  if (op == Op::kExists) return !std::holds_alternative<std::nullptr_t>(value->data);
  if (op == Op::kIn) {
    const auto is_before = [&](const Value* wanted) { return total_order(*value, *wanted) > 0; };
    const auto at = std::partition_point(rule.values.begin(), rule.values.end(), is_before);
    return at != rule.values.end() && total_order(*value, **at) == 0;
  }
  const Value& wanted = rule.filter->values.front();
  if (op == Op::kContains) return has_item(*value, wanted, stop);
  if (op == Op::kEq || op == Op::kNe) return (total_order(*value, wanted) == 0) == (op == Op::kEq);
  const std::optional<int> order = compare(*value, wanted);
  return order && order_holds(op, *order);
}

bool matches_stored(const Filter& filter, ByteSpan metadata) {
  const std::function<bool()> never = [] { return false; };
  StopCheck stop(never);
  return PreparedFilter(filter, stop).matches(metadata, stop);
}

}  // namespace vw::filter
