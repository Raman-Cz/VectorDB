// The text form of a workload entry, for failure reports.
#include "model/workload.h"

#include <algorithm>
#include <bit>

#include "model/words.h"

namespace vw::model {
namespace {

using filter::Filter;
using filter::List;
using filter::Object;
using filter::Value;

std::string quoted(const std::string& text) { return "\"" + printable(text, 60) + "\""; }

template <class Items, class Show>
std::string joined(const Items& items, Show show, size_t limit = 12) {
  std::string out;
  size_t count = 0;
  for (const auto& item : items) {
    if (count == limit) return out + ", ... " + std::to_string(items.size()) + " in all";
    out += (count++ == 0 ? "" : ", ") + show(item);
  }
  return out;
}

std::string numbers(const std::vector<float>& vector) {
  return "[" + joined(vector, [](float x) { return describe(Value{static_cast<double>(x)}); }) + "]";
}

std::string text_of(const Filter& filter) {
  static const char* const kNames[] = {"eq", "ne", "in", "lt", "lte", "gt", "gte", "exists", "contains", "and", "or", "not"};
  std::string out = std::string(kNames[static_cast<size_t>(filter.op)]) + "(";
  if (!filter.children.empty()) return out + joined(filter.children, text_of) + ")";
  return out + filter.field + ": " + joined(filter.values, [](const Value& v) { return describe(v); }) + ")";
}

std::string text_of(const Include& include) {
  return std::string(" include ") + (include.vectors ? "v" : "-") + (include.texts ? "t" : "-") + (include.metadata ? "m" : "-");
}

std::string text_of(const VectorFieldSpec& field) {
  static const char* const kMetrics[] = {"?", "cosine", "dot", "l2"};
  return field.name + ":" + std::to_string(field.dim) + ":" + kMetrics[static_cast<size_t>(field.metric)];
}

std::string text_of(const IndexedFieldSpec& field) {
  static const char* const kTypes[] = {"?", "string", "int", "float", "bool"};
  return field.name + ":" + kTypes[static_cast<size_t>(field.type)];
}

std::string text_of(const CollectionSpec& spec) {
  return quoted(spec.name) + " vectors {" + joined(spec.vectors, [](const auto& f) { return text_of(f); }) + "} default " +
         quoted(spec.default_vector) + " text {" + joined(spec.texts, quoted) + "} fields {" +
         joined(spec.fields, [](const auto& f) { return text_of(f); }) + "}";
}

std::string text_of(const SchemaChange& change) {
  std::string out;
  if (change.add_vector) out += "add_vector " + text_of(*change.add_vector);
  if (change.drop_vector) out += "drop_vector " + *change.drop_vector;
  if (change.default_vector) out += "default_vector " + *change.default_vector + (change.force ? " by force" : "");
  if (change.add_text) out += "add_text " + *change.add_text;
  if (change.add_field) out += "add_field " + text_of(*change.add_field);
  return out;
}

std::string text_of(const RowChange& change) {
  std::string out = "{" + quoted(change.id);
  for (const auto& [name, vector] : change.vectors) out += " " + name + "=" + (vector ? numbers(*vector) : "removed");
  for (const auto& [name, text] : change.texts) out += " " + name + "=" + (text ? quoted(*text) : "removed");
  for (const auto& [name, value] : change.metadata) out += " " + name + "=" + (value ? describe(*value) : "removed");
  return out + "}";
}

std::string text_of(const SearchRequest& request) {
  std::string out = " k=" + std::to_string(request.k);
  if (request.vector) out += " vector " + request.vector_field + numbers(*request.vector);
  if (request.text) out += " text " + quoted(*request.text) + " in {" + joined(request.text_fields, quoted) + "}";
  if (request.filter) out += " filter " + text_of(*request.filter);
  if (request.exact) out += " exact";
  if (request.effort != 100) out += " effort=" + std::to_string(request.effort);
  if (request.time_limit_ms != 0) out += " time_limit=" + std::to_string(request.time_limit_ms);
  return out + text_of(request.include);
}

std::string text_of(Fault fault) {
  static const char* const kNames[] = {"power cut", "process kill", "failed change", "failed sync", "failed read",
                                       "little free space", "full disk at a change", "clock forward", "clock back"};
  return kNames[static_cast<size_t>(fault)];
}

}  // namespace

std::string printable(const std::string& text, size_t limit) {
  std::string out;
  for (size_t at = 0; at < text.size();) {
    const size_t start = at;
    const std::optional<char32_t> character = next_character(text, at);
    if (at > limit) return out + "... " + std::to_string(text.size()) + " bytes";
    if (character && *character >= 0x20 && *character != 0x7F) {
      out += text.substr(start, at - start);
      continue;
    }
    constexpr const char* kDigits = "0123456789ABCDEF";
    const auto byte = static_cast<unsigned char>(text[start]);
    out += {'\\', 'x', kDigits[byte >> 4], kDigits[byte & 15]};
  }
  return out;
}

std::string describe(const Value& value) {
  if (std::holds_alternative<std::nullptr_t>(value.data)) return "null";
  if (const auto* flag = std::get_if<bool>(&value.data)) return *flag ? "true" : "false";
  if (const auto* number = std::get_if<int64_t>(&value.data)) return std::to_string(*number);
  if (const auto* number = std::get_if<double>(&value.data)) {
    char buffer[40];
    static_cast<void>(std::snprintf(buffer, sizeof(buffer), "%.9gf", *number));
    return buffer;
  }
  if (const auto* text = std::get_if<std::string>(&value.data)) return quoted(*text);
  if (const auto* list = std::get_if<List>(&value.data)) {
    return "[" + joined(*list, [](const Value& v) { return describe(v); }) + "]";
  }
  return "{" + joined(std::get<Object>(value.data), [](const auto& item) { return item.first + ": " + describe(item.second); }) + "}";
}

std::string describe(const Row& row) {
  std::string out = "{" + quoted(row.id);
  for (const auto& [name, vector] : row.vectors) out += " " + name + "=" + numbers(vector);
  for (const auto& [name, text] : row.texts) out += " " + name + "=" + quoted(text);
  for (const auto& [name, value] : row.metadata) out += " " + name + "=" + describe(value);
  return out + "}";
}

std::string describe(const Op& op) {
  const std::string level = op.durability == Durability::kDisk ? " [disk]" : " [os]";
  const auto show_row = [](const Row& row) { return describe(row); };
  const auto show_change = [](const RowChange& change) { return text_of(change); };
  switch (op.kind) {
    case OpKind::kCreate: return "create " + text_of(op.spec);
    case OpKind::kDrop: return "drop " + op.collection;
    case OpKind::kSchema: return "change " + op.collection + ": " + text_of(op.change);
    case OpKind::kPut: return "put " + op.collection + level + " " + joined(op.rows, show_row);
    case OpKind::kSet: return "set " + op.collection + level + " " + joined(op.changes, show_change);
    case OpKind::kRemove: return "delete " + op.collection + level + " " + joined(op.ids, quoted);
    case OpKind::kRemoveWhere: return "delete " + op.collection + level + " where " + text_of(*op.filter);
    case OpKind::kCountWhere: return "count " + op.collection + " where " + text_of(*op.filter);
    case OpKind::kGet: return "get " + op.collection + " " + joined(op.ids, quoted) + text_of(op.include);
    case OpKind::kList:
      return "list " + op.collection + " limit " + std::to_string(op.list.limit) + " after " + quoted(op.list.after) +
             (op.list.missing_vector.empty() ? "" : " missing " + op.list.missing_vector) +
             (op.list.filter ? " filter " + text_of(*op.list.filter) : "") + text_of(op.list.include);
    case OpKind::kSearch: return "search " + op.collection + text_of(op.search);
    case OpKind::kCheck: return "check";
    case OpKind::kFlush: return "flush";
    case OpKind::kMerge: return "merge";
    case OpKind::kPurge: return op.amount == 0 ? "purge" : "purge, and wait for it";
    case OpKind::kBackup: return "backup";
    case OpKind::kStep: return "one step of background work";
    case OpKind::kDrain: return "all background work";
    case OpKind::kAge: return "the purge age passes";
    case OpKind::kReopen: return "close and open";
    case OpKind::kFault: return "FAULT: " + text_of(op.fault) + ", " + std::to_string(op.amount);
    case OpKind::kFreeDisk: return "the disk has space again";
    case OpKind::kUnreadable: return "FAULT: one file cannot be read";
    case OpKind::kDamage: return "FAULT: damaged bytes";
  }
  return "?";
}

bool is_rare(const std::string& text) { return text.find("zq") != std::string::npos; }

bool is_rare(const std::vector<float>& vector) {
  return vector.size() >= 2 && std::all_of(vector.begin(), vector.end(), [](float number) {
           return (std::bit_cast<uint32_t>(number) & 0xFFU) != 0;
         });
}

}  // namespace vw::model
