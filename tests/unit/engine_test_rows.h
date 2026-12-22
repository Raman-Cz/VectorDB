// Small helpers for the tests of the engine: schemas and rows that are ready for a memtable.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "engine/memtable.h"
#include "test_util.h"

namespace vw::test {

using index::Metric;

inline const HashKey kKey = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

inline filter::Value value(int64_t number) { return {number}; }
inline filter::Value value(int number) { return {int64_t{number}}; }
inline filter::Value value(double number) { return {number}; }
inline filter::Value value(bool flag) { return {flag}; }
inline filter::Value value(const char* text) { return {std::string(text)}; }
inline filter::Value value(const std::string& text) { return {text}; }
inline filter::Value null_value() { return {nullptr}; }

struct TestRow {
  std::string id;
  std::map<uint32_t, std::vector<float>> vectors;
  std::map<uint32_t, std::string> texts;
  filter::Object metadata;
};

inline PreparedRow prepared(const TestRow& row) {
  PreparedRow out;
  out.stored.id = row.id;
  for (const auto& [field, values] : row.vectors) out.stored.vectors.push_back({field, values});
  for (const auto& [field, text] : row.texts) {
    out.stored.texts.push_back({field, text});
    out.words[field] = text::count_words(text);
  }
  ByteWriter metadata;
  filter::write_object(metadata, row.metadata);
  out.stored.metadata = metadata.take();
  return out;
}

inline store::VectorField vector_field(uint32_t id, const std::string& name, uint32_t dim, Metric metric) {
  return {id, name, dim, static_cast<uint8_t>(metric), ""};
}
inline store::IndexedField indexed_field(uint32_t id, const std::string& name, filter::FieldType type) {
  return {id, name, static_cast<uint8_t>(type)};
}

inline void set_metrics(Memtable& table, const store::Schema& schema) {
  for (const store::VectorField& field : schema.vectors) table.set_metric(field.id, metric_of(field), field.dim);
}

inline std::vector<uint32_t> rows_in(const Bitmap& rows) {
  std::vector<uint32_t> out;
  rows.for_each([&](uint32_t row) { out.push_back(row); });
  return out;
}

inline const std::function<bool()> kNoLimit;

}  // namespace vw::test
