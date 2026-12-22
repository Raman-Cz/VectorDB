#include "engine/prepare.h"

#include <cmath>

#include "base/plant.h"
#include "base/utf8.h"
#include "engine/catalog.h"

namespace vw {
namespace {

Status no_field(const char* kind, const std::string& name) {
  return {Code::kNotFound, std::string("there is no ") + kind + " field " + name};
}

Status check_text_size(uint64_t bytes) {
  if (bytes <= kMaxTextOfRow) return {};
  return {Code::kTooLarge, "the text of one row has " + std::to_string(bytes) + " bytes, the limit is 4 MiB"};
}

Status check_text(const std::string& name, const std::string& text) {
  return valid_utf8(text) ? Status() : invalid("the text in " + name + " is not valid UTF-8");
}

Status check_types(const store::Schema& schema, const filter::Object& metadata) {
  for (const store::IndexedField& field : schema.fields) {
    const auto value = metadata.find(field.name);
    if (value == metadata.end() || filter::accepts(type_of(field), value->second)) continue;
    return invalid("the value of " + field.name + " is not of the type " + filter::field_type_name(type_of(field)));
  }
  return {};
}

Result<Bytes> store_metadata(const store::Schema& schema, const filter::Object& metadata) {
  VW_TRY(filter::check_metadata(metadata));
  VW_TRY(check_types(schema, metadata));
  ByteWriter out;
  filter::write_object(out, metadata);
  return out.take();
}

Status in_row(const Status& status, const std::string& id) { return status.with_context("row " + id); }

// The parts of a row that hold text and vectors, in the order of the field numbers.
PreparedRow assemble(std::string id, std::map<uint32_t, std::vector<float>> vectors,
                     std::map<uint32_t, std::string> texts, std::map<uint32_t, text::Counted> words, Bytes metadata) {
  PreparedRow out;
  out.stored.id = std::move(id);
  for (auto& [field, values] : vectors) out.stored.vectors.push_back({field, std::move(values)});
  for (auto& [field, text] : texts) out.stored.texts.push_back({field, std::move(text)});
  out.stored.metadata = std::move(metadata);
  out.words = std::move(words);
  return out;
}

Result<PreparedRow> prepare_parts(const store::Schema& schema, Row& row) {
  std::map<uint32_t, std::vector<float>> vectors;
  for (const auto& [name, values] : row.vectors) {
    const store::VectorField* field = find_vector(schema, name);
    if (field == nullptr) return no_field("vector", name);
    auto ready = index::prepare_vector(values, field->dim, metric_of(*field));
    if (!ready.ok()) return ready.status().with_context("vector '" + name + "'");
    vectors.emplace(field->id, std::move(ready).value());
  }
  uint64_t text_bytes = 0;
  for (const auto& [name, text] : row.texts) text_bytes += text.size();
  VW_TRY(check_text_size(text_bytes));
  std::map<uint32_t, std::string> texts;
  std::map<uint32_t, text::Counted> words;
  for (auto& [name, text] : row.texts) {
    const store::TextField* field = find_text(schema, name);
    if (field == nullptr) return no_field("text", name);
    VW_TRY(check_text(name, text));
    words.emplace(field->id, text::count_words(text));
    texts.emplace(field->id, std::move(text));
  }
  VW_ASSIGN(Bytes metadata, store_metadata(schema, row.metadata));
  return assemble(std::move(row.id), std::move(vectors), std::move(texts), std::move(words), std::move(metadata));
}

// The engine stores the unit vector for cosine. A stored vector of another length would give wrong
// scores without any sign.
Status check_stored_vector(const store::VectorField& field, const std::vector<float>& values) {
  if (values.size() != field.dim) {
    return damaged("a vector in " + field.name + " has " + std::to_string(values.size()) + " numbers, not " +
                   std::to_string(field.dim));
  }
  VW_TRY(index::prepare_vector(values, field.dim, metric_of(field)).status());
  if (metric_of(field) != index::Metric::kCosine) return {};
  double squares = 0;
  for (const float value : values) squares += static_cast<double>(value) * static_cast<double>(value);
  // Each number was rounded to 24 bits, so the error is far below this limit.
  return std::abs(squares - 1.0) < 1e-4 ? Status() : damaged("a vector in " + field.name + " does not have the length 1");
}

Result<PreparedRow> prepare_stored_parts(const store::Schema& schema, StoredRow row) {
  VW_TRY(check_id(row.id));
  for (const StoredVector& vector : row.vectors) {
    const store::VectorField* field = find_vector(schema, vector.field);
    if (field == nullptr) return no_field("vector", "number " + std::to_string(vector.field));
    if (!VW_PLANT("engine.replayed_vector_not_checked")) VW_TRY(check_stored_vector(*field, vector.values));
  }
  uint64_t text_bytes = 0;
  PreparedRow out;
  for (const StoredText& text : row.texts) {
    const store::TextField* field = find_text(schema, text.field);
    if (field == nullptr) return no_field("text", "number " + std::to_string(text.field));
    VW_TRY(check_text(field->name, text.text));
    text_bytes += text.text.size();
    out.words.emplace(text.field, text::count_words(text.text));
  }
  VW_TRY(check_text_size(text_bytes));
  VW_ASSIGN(const filter::Object metadata, filter::read_object(row.metadata));
  VW_TRY(filter::check_metadata(metadata));
  VW_TRY(check_types(schema, metadata));
  out.stored = std::move(row);
  return out;
}

}  // namespace

Result<PreparedRow> prepare_row(const store::Schema& schema, Row row) {
  VW_TRY(check_id(row.id));
  const std::string id = row.id;
  auto prepared = prepare_parts(schema, row);
  if (!prepared.ok()) return in_row(prepared.status(), id);
  return prepared;
}

Result<PreparedChange> prepare_change(const store::Schema& schema, RowChange change) {
  VW_TRY(check_id(change.id));
  PreparedChange out;
  for (const auto& [name, values] : change.vectors) {
    const store::VectorField* field = find_vector(schema, name);
    if (field == nullptr) return in_row(no_field("vector", name), change.id);
    auto& target = out.vectors[field->id];
    if (!values.has_value()) continue;
    auto ready = index::prepare_vector(*values, field->dim, metric_of(*field));
    if (!ready.ok()) return in_row(ready.status().with_context("vector '" + name + "'"), change.id);
    target = std::move(ready).value();
  }
  for (auto& [name, text] : change.texts) {
    const store::TextField* field = find_text(schema, name);
    if (field == nullptr) return in_row(no_field("text", name), change.id);
    if (text.has_value()) {
      VW_TRY(in_row(check_text_size(text->size()), change.id));
      VW_TRY(in_row(check_text(name, *text), change.id));
      out.words.emplace(field->id, text::count_words(*text));
    }
    out.texts.emplace(field->id, std::move(text));
  }
  filter::Object named;
  for (const auto& [key, value] : change.metadata) named.emplace(key, value.has_value() ? *value : filter::Value{});
  VW_TRY(in_row(store_metadata(schema, named).status(), change.id));
  out.id = std::move(change.id);
  out.metadata = std::move(change.metadata);
  return out;
}

Result<ChangedRow> ChangedRow::load(const store::Schema& schema, const RowSource& source, uint32_t row) {
  ChangedRow out;
  out.id_ = source.id(row);
  for (const store::VectorField& field : schema.vectors) {
    const std::span<const float> values = source.vector(field.id, row);
    if (!values.empty()) out.vectors_.emplace(field.id, std::vector<float>(values.begin(), values.end()));
  }
  for (const store::TextField& field : schema.texts) {
    VW_ASSIGN(std::optional<std::string> text, source.text(field.id, row));
    if (text.has_value()) out.texts_.emplace(field.id, std::move(*text));
  }
  VW_ASSIGN(out.metadata_, filter::read_object(source.metadata(row)));
  return out;
}

void ChangedRow::apply(const PreparedChange& change) {
  for (const auto& [field, values] : change.vectors) {
    if (values.has_value()) {
      vectors_[field] = *values;
    } else {
      vectors_.erase(field);
    }
  }
  for (const auto& [field, text] : change.texts) {
    if (text.has_value()) {
      texts_[field] = *text;
      words_[field] = change.words.at(field);
    } else {
      texts_.erase(field);
      words_.erase(field);
    }
  }
  for (const auto& [key, value] : change.metadata) {
    if (value.has_value()) {
      metadata_[key] = *value;
    } else {
      metadata_.erase(key);
    }
  }
}

Result<PreparedRow> ChangedRow::finish(const store::Schema& schema) && {
  uint64_t text_bytes = 0;
  for (const auto& [field, text] : texts_) {
    text_bytes += text.size();
    // Only the new texts came with their words.
    if (!words_.contains(field)) words_.emplace(field, text::count_words(text));
  }
  VW_TRY(in_row(check_text_size(text_bytes), id_));
  auto metadata = store_metadata(schema, metadata_);
  if (!metadata.ok()) return in_row(metadata.status(), id_);
  return assemble(std::move(id_), std::move(vectors_), std::move(texts_), std::move(words_), std::move(metadata).value());
}

Status check_row(const store::Schema& schema, const StoredRow& row) {
  const auto dropped = [&](const char* kind) {
    return in_row({Code::kNotFound, std::string("its ") + kind + " field was dropped while the request waited"}, row.id);
  };
  for (const StoredVector& vector : row.vectors) {
    if (find_vector(schema, vector.field) == nullptr) return dropped("vector");
  }
  for (const StoredText& text : row.texts) {
    if (find_text(schema, text.field) == nullptr) return dropped("text");
  }
  VW_ASSIGN(const filter::Object metadata, filter::read_object(row.metadata));
  return in_row(check_types(schema, metadata), row.id);
}

Result<PreparedRow> prepare_stored(const store::Schema& schema, StoredRow row) {
  const std::string id = row.id;
  auto prepared = prepare_stored_parts(schema, std::move(row));
  if (prepared.ok()) return prepared;
  return damaged("row " + id + " in the log does not fit the collection " + schema.name + ": " + prepared.status().message());
}

}  // namespace vw
