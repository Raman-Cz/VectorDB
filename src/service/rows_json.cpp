#include "service/rows_json.h"

#include <type_traits>

#include "base/check.h"
#include "base/plant.h"
#include "engine/rows.h"

namespace vw::service {
namespace {

template <class Part>
inline constexpr bool kCanBeRemoved = false;
template <class Plain>
inline constexpr bool kCanBeRemoved<std::optional<Plain>> = true;

bool is_null(const Json& json) { return std::holds_alternative<std::nullptr_t>(json.data); }

// One vector or one text. In a set, a null leaves `out` empty, and that removes the part.
template <class Plain, class Part>
Status read_part(Json json, Part& out, const std::string& name, const char* expected) {
  if (auto* value = std::get_if<Plain>(&json.data)) {
    out = std::move(*value);
    return {};
  }
  if (kCanBeRemoved<Part> && is_null(json)) return {};
  return invalid(name + " must be " + expected + (kCanBeRemoved<Part> ? " or null" : ""));
}

// "vectors": {"v1": ...} and "text": {"body": ...}
template <class Plain, class Parts>
Status read_named_parts(Json json, Parts& out, const char* kind, const char* expected) {
  auto* object = std::get_if<JsonObject>(&json.data);
  if (object == nullptr) return invalid(std::string("the ") + kind + " part must be an object with field names");
  for (auto& [name, content] : *object) {
    VW_TRY(read_part<Plain>(std::move(content), out[name], std::string(kind) + " " + in_quotes(name), expected));
  }
  return {};
}

Status read_metadata(Json json, filter::Object& out) {
  VW_ASSIGN(filter::Value value, to_value(std::move(json)));
  auto* object = std::get_if<filter::Object>(&value.data);
  if (object == nullptr) return invalid("the metadata must be an object");
  out = std::move(*object);
  return {};
}
Status read_metadata(Json json, std::map<std::string, std::optional<filter::Value>>& out) {
  auto* object = std::get_if<JsonObject>(&json.data);
  if (object == nullptr) return invalid("the metadata must be an object");
  for (auto& [key, content] : *object) {
    std::optional<filter::Value>& target = out[key];
    if (is_null(content) && !VW_PLANT("service.set_stores_null")) continue;
    VW_ASSIGN(target, to_value(std::move(content)));
  }
  return {};
}

// --- Filters ---

struct Rule {
  std::string_view name;
  filter::Op op;
};
constexpr Rule kComparisons[] = {{"eq", filter::Op::kEq},   {"ne", filter::Op::kNe},   {"lt", filter::Op::kLt},
                                 {"lte", filter::Op::kLte}, {"gt", filter::Op::kGt},   {"gte", filter::Op::kGte},
                                 {"in", filter::Op::kIn},   {"contains", filter::Op::kContains}};

// [field, value], and for `in`: [field, [values]]
Status read_comparison(const std::string& name, Json content, filter::Filter& out) {
  auto* pair = std::get_if<JsonList>(&content.data);
  if (pair == nullptr || pair->size() != 2 || !std::holds_alternative<std::string>((*pair)[0].data)) {
    return invalid("the filter " + in_quotes(name) + " needs a list of a field name and a value");
  }
  out.field = std::move(std::get<std::string>((*pair)[0].data));
  if (out.op != filter::Op::kIn) {
    VW_ASSIGN(filter::Value value, to_value(std::move((*pair)[1])));
    out.values.push_back(std::move(value));
    return {};
  }
  auto* values = std::get_if<JsonList>(&(*pair)[1].data);
  if (values == nullptr) return invalid("the filter 'in' needs a list of values");
  for (Json& item : *values) {
    VW_ASSIGN(filter::Value value, to_value(std::move(item)));
    out.values.push_back(std::move(value));
  }
  return {};
}

Status read_children(const std::string& name, Json content, filter::Filter& out) {
  auto* list = std::get_if<JsonList>(&content.data);
  if (list == nullptr) return invalid("the filter " + in_quotes(name) + " needs a list of filters");
  for (Json& item : *list) {
    VW_ASSIGN(filter::Filter child, to_filter(std::move(item)));
    out.children.push_back(std::move(child));
  }
  return {};
}

}  // namespace

// The depth was limited while the text was read, so this cannot use up the stack.
Result<filter::Value> to_value(Json json) {
  return std::visit(
      [](auto&& content) -> Result<filter::Value> {
        using Content = std::decay_t<decltype(content)>;
        if constexpr (std::is_same_v<Content, JsonList>) {
          filter::List list;
          list.reserve(content.size());
          for (Json& item : content) {
            VW_ASSIGN(filter::Value value, to_value(std::move(item)));
            list.push_back(std::move(value));
          }
          return filter::Value{std::move(list)};
        } else if constexpr (std::is_same_v<Content, JsonObject>) {
          filter::Object object;
          for (auto& [key, item] : content) {
            VW_ASSIGN(filter::Value value, to_value(std::move(item)));
            object.emplace_hint(object.end(), key, std::move(value));
          }
          return filter::Value{std::move(object)};
        } else if constexpr (std::is_same_v<Content, Floats>) {
          return invalid("a vector cannot stand here");
        } else {
          return filter::Value{std::move(content)};
        }
      },
      std::move(json.data));
}

Result<filter::Filter> to_filter(Json json) {
  auto* object = std::get_if<JsonObject>(&json.data);
  if (object == nullptr || object->size() != 1) return invalid("a filter must be an object with exactly one rule");
  auto& [name, content] = *object->begin();
  filter::Filter out;
  for (const Rule& rule : kComparisons) {
    if (name != rule.name) continue;
    out.op = rule.op;
    VW_TRY(read_comparison(name, std::move(content), out));
    return out;
  }
  if (name == "and" || name == "or") {
    out.op = name == "and" ? filter::Op::kAnd : filter::Op::kOr;
    VW_TRY(read_children(name, std::move(content), out));
    return out;
  }
  if (name == "not") {
    out.op = filter::Op::kNot;
    VW_ASSIGN(filter::Filter child, to_filter(std::move(content)));
    out.children.push_back(std::move(child));
    return out;
  }
  if (name == "exists") {
    out.op = filter::Op::kExists;
    if (!std::holds_alternative<std::string>(content.data)) return invalid("the filter 'exists' needs a field name");
    out.field = std::move(std::get<std::string>(content.data));
    return out;
  }
  return invalid("there is no filter " + in_quotes(name));
}

// --- Rows ---

Status RowReader::load_spec() {
  if (spec_) return {};
  const Stats stats = database_.stats();
  const auto found = stats.collections.find(collection_);
  if (found == stats.collections.end()) return {Code::kNotFound, "there is no collection " + in_quotes(collection_)};
  spec_ = found->second.spec;
  return {};
}

Result<std::string> RowReader::default_vector() {
  VW_TRY(load_spec());
  if (!spec_->default_vector.empty()) return spec_->default_vector;
  return invalid("the collection has no default vector field, so \"vector\" has no meaning here");
}
Result<std::string> RowReader::only_text_field() {
  VW_TRY(load_spec());
  if (spec_->texts.size() == 1) return spec_->texts.front();
  return invalid("the collection has " + std::to_string(spec_->texts.size()) +
                 " text fields, so \"text\" must be an object with field names");
}

template <class AnyRow>
Status RowReader::read_vectors(Fields& fields, AnyRow& row) {
  if (std::optional<Json> named = fields.take("vectors")) {
    VW_TRY(read_named_parts<Floats>(std::move(*named), row.vectors, "vector", "a list of numbers"));
  }
  std::optional<Json> only = fields.take("vector");
  if (!only) return {};
  // A client can send null for "I have no vector". Taking it as "remove the vector" could lose data.
  if (is_null(*only)) return invalid("'vector' must be a list of numbers. To remove a vector, use set with \"vectors\": {\"name\": null}");
  VW_ASSIGN(const std::string field, default_vector());
  const auto [place, is_new] = row.vectors.try_emplace(field);
  if (!is_new) return invalid("the row has the vector " + in_quotes(field) + " twice, as 'vector' and in 'vectors'");
  return read_part<Floats>(std::move(*only), place->second, "'vector'", "a list of numbers");
}

template <class AnyRow>
Status RowReader::read_texts(Fields& fields, AnyRow& row) {
  std::optional<Json> text = fields.take("text");
  if (!text) return {};
  if (std::holds_alternative<JsonObject>(text->data)) {
    return read_named_parts<std::string>(std::move(*text), row.texts, "text", "a string");
  }
  if (!std::holds_alternative<std::string>(text->data)) return invalid("'text' must be a string or an object with field names");
  VW_ASSIGN(const std::string field, only_text_field());
  row.texts[field] = std::move(std::get<std::string>(text->data));
  return {};
}

template <class AnyRow>
Result<AnyRow> RowReader::read(Json json) {
  VW_ASSIGN(Fields fields, Fields::of(std::move(json), "a row"));
  AnyRow row;
  VW_TRY(fields.require("id", row.id));
  VW_TRY(check_id(row.id));  // the engine checks it too, but its message cannot say which row it was
  VW_TRY(read_vectors(fields, row));
  VW_TRY(read_texts(fields, row));
  if (std::optional<Json> metadata = fields.take("metadata")) VW_TRY(read_metadata(std::move(*metadata), row.metadata));
  VW_TRY(fields.finish());
  return row;
}
template Result<Row> RowReader::read<Row>(Json json);
template Result<RowChange> RowReader::read<RowChange>(Json json);

// --- Answers ---

Status read_include(Fields& fields, Include& out) {
  if (!fields.has("include")) return {};
  std::vector<std::string> parts;
  VW_TRY(fields.read("include", parts));
  out = {};
  for (const std::string& part : parts) {
    if (part == "vectors") {
      out.vectors = true;
    } else if (part == "text") {
      out.texts = true;
    } else if (part == "metadata") {
      out.metadata = true;
    } else {
      return invalid("'include' knows vectors, text and metadata, but not " + in_quotes(part));
    }
  }
  return {};
}

namespace {

void write_value(JsonWriter& out, const filter::Value& value) {
  std::visit(
      [&](const auto& content) {
        using Content = std::decay_t<decltype(content)>;
        if constexpr (std::is_same_v<Content, std::nullptr_t>) {
          out.null();
        } else if constexpr (std::is_same_v<Content, filter::List>) {
          out.begin_list();
          for (const filter::Value& item : content) write_value(out, item);
          out.end_list();
        } else if constexpr (std::is_same_v<Content, filter::Object>) {
          out.begin_object();
          for (const auto& [key, item] : content) {
            out.key(key);
            write_value(out, item);
          }
          out.end_object();
        } else {
          out.value(content);
        }
      },
      value.data);
}

}  // namespace

void write_row(JsonWriter& out, const Row& row, Include include) {
  out.member("id", row.id);
  if (include.vectors) {
    out.key("vectors");
    out.begin_object();
    for (const auto& [name, vector] : row.vectors) out.member(name, vector);
    out.end_object();
  }
  if (include.texts) {
    out.key("text");
    out.begin_object();
    for (const auto& [name, text] : row.texts) out.member(name, text);
    out.end_object();
  }
  if (include.metadata) {
    out.key("metadata");
    out.begin_object();
    for (const auto& [key, value] : row.metadata) {
      out.key(key);
      write_value(out, value);
    }
    out.end_object();
  }
}

}  // namespace vw::service
