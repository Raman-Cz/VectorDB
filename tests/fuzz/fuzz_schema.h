// The one collection of the targets that need a schema, and rows for it.
#pragma once

#include <cmath>
#include <string>
#include <vector>

#include "base/check.h"
#include "engine/memtable.h"
#include "engine/prepare.h"
#include "engine/segment.h"
#include "../unit/engine_test_content.h"
#include "fuzz_files.h"
#include "fuzz_sections.h"
#include "store/manifest.h"

namespace vw::fuzz {

inline constexpr HashKey kKey = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
inline constexpr uint64_t kSegmentNumber = 34;
inline constexpr uint64_t kGraphNumber = 35;

// Vector fields 1 (cosine) and 2 (l2), text fields 3 and 4, and one declared field of each type.
inline store::Schema fuzz_schema() {
  using filter::FieldType;
  store::Schema schema;
  schema.collection = 1;
  schema.name = "docs";
  schema.version = 1;
  schema.next_field_id = 9;
  schema.default_vector = 1;
  schema.vectors = {{1, "v1", 4, static_cast<uint8_t>(index::Metric::kCosine), "model"},
                    {2, "v2", 2, static_cast<uint8_t>(index::Metric::kL2), ""}};
  schema.texts = {{3, "body"}, {4, "title"}};
  schema.fields = {{5, "tenant", static_cast<uint8_t>(FieldType::kString)},
                   {6, "year", static_cast<uint8_t>(FieldType::kInt)},
                   {7, "price", static_cast<uint8_t>(FieldType::kFloat)},
                   {8, "open", static_cast<uint8_t>(FieldType::kBool)}};
  return schema;
}

// Row `i` of a seed. Some rows lack each part.
inline Row seed_row(uint32_t i) {
  const auto number = static_cast<float>(i);
  Row row;
  row.id = "row-" + std::to_string(i);
  if (i % 5 != 4) row.vectors["v1"] = {std::sin(number), std::cos(number), 0.5F, 0.1F * number};
  if (i % 2 == 0) row.vectors["v2"] = {number, -number};
  if (i % 3 != 2) row.texts["body"] = i % 4 == 0 ? "red blue red" : "blue green " + std::to_string(i);
  if (i % 7 == 1) row.texts["title"] = "red \xC3\x89t\xC3\xA9 \xE4\xB8\xAD\xE6\x96\x87";
  row.metadata["tenant"].data = std::string(i % 2 == 0 ? "a" : "b");
  row.metadata["year"].data = int64_t{2000 + i % 4};
  if (i % 3 == 0) row.metadata["price"].data = 1.5 * i;
  if (i % 4 == 0) row.metadata["open"].data = i % 8 == 0;
  if (i % 6 == 0) row.metadata["price"].data = nullptr;
  if (i % 5 == 0) row.metadata["tags"].data = filter::List{{std::string("x")}, {int64_t{7}}, {filter::Object{{"k", {true}}}}};
  return row;
}

inline store::SegmentContent seed_content(const store::Schema& schema, uint32_t rows) {
  Memtable table(kKey);
  for (const store::VectorField& field : schema.vectors) table.set_metric(field.id, metric_of(field), field.dim);
  Pick pick{&table, {}};
  for (uint32_t i = 0; i < rows; ++i) {
    auto row = prepare_row(schema, seed_row(i));
    VW_CHECK(row.ok());
    pick.rows.push_back(table.add(std::move(row).value(), 1));
  }
  ThreadPool pool(0);
  auto content = build_content(schema, {pick}, kKey, pool);
  VW_CHECK(content.ok());
  return std::move(content).value();
}

// The manifest of a database with one segment of 40 rows, its graph for the field "v1", and a log.
inline store::Manifest base_manifest(uint64_t segment_bytes) {
  store::Manifest manifest;
  manifest.database_id = kDatabase;
  manifest.secret.fill(9);
  manifest.generation = 3;
  manifest.epoch = 5;
  manifest.next_file_number = 91;
  manifest.next_collection = 2;
  manifest.flushed_seq = 50;
  manifest.oldest_log = 90;
  manifest.first_group = 4;
  manifest.durable_group = 3;
  manifest.schemas = {fuzz_schema()};
  manifest.segments = {{kSegmentNumber, 1, 40, segment_bytes, {{1, kGraphNumber}}, {1, 5, 20}, 5}};
  return manifest;
}

// The right content of that graph file.
inline Bytes base_graph(Fs& disk, const std::string& folder, uint64_t segment_bytes) {
  store::SegmentEntry entry = base_manifest(segment_bytes).segments[0];
  const auto segment = Segment::open(disk, folder, kDatabase, entry, fuzz_schema(), kKey);
  VW_CHECK(segment.ok());
  ThreadPool pool(0);
  auto graph = segment.value()->build_graph(1, pool, nullptr);
  VW_CHECK(graph.ok());
  return std::move(graph).value();
}

}  // namespace vw::fuzz
