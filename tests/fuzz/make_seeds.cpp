// Writes the first inputs of each target: make_seeds <folder>. It creates <folder>/<target>/<number>.
// They are correct files and requests, so that libFuzzer starts behind the first checks.
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>

#include "engine/request.h"
#include "engine/segment_sections.h"
#include "fs/sim_fs.h"
#include "fuzz_schema.h"
#include "fuzz_vectors.h"
#include "store/manifest.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

std::map<std::string, std::vector<Bytes>> seeds;

void add(const std::string& target, Bytes bytes) { seeds[target].push_back(std::move(bytes)); }

template <class T>
T must(Result<T> result) {
  if (!result.ok()) std::cerr << result.status().to_string() << "\n";
  VW_CHECK(result.ok());
  return std::move(result).value();
}

void container_seeds() {
  const store::FileIdentity segment{store::FileKind::kSegment, kDatabase, 34};
  const Bytes text(1000, 'a');
  add("container", container_bytes({}, segment));
  add("container", container_bytes({{"one", text}}, segment));
  add("container", container_bytes({{"one", {}}, {"two", Bytes(64, 1)}, {"three", Bytes(65, 2)}}, segment));
  add("container", container_bytes({{"large", Bytes(70000, 3)}, {"small", {1}}}, segment));
  add("container", container_bytes({{"state", text}, {"schemas", text}}, {store::FileKind::kManifest, kDatabase, 0}));
  Sections many;
  for (int i = 0; i < 100; ++i) many.push_back({"s" + std::to_string(i), Bytes(static_cast<size_t>(i))});
  add("container", container_bytes(many, segment));
}

store::Manifest seed_manifest(uint32_t segments) {
  store::Manifest manifest;
  manifest.database_id = kDatabase;
  manifest.secret.fill(9);
  manifest.generation = 3;
  manifest.epoch = 77;
  manifest.next_file_number = 100;
  manifest.next_collection = 5;
  manifest.flushed_seq = 50;
  manifest.oldest_log = 99;
  manifest.first_group = 4;
  manifest.durable_group = 6;
  manifest.purge_started = 20;
  manifest.purge_completed = 10;
  manifest.schemas = {fuzz_schema()};
  for (uint32_t i = 0; i < segments; ++i) {
    store::SegmentEntry entry{1 + 2 * uint64_t{i}, 1, 40, 9000, {}, {}, 0};
    if (i % 2 == 0) entry.graphs[1] = 2 + 2 * uint64_t{i};
    for (uint32_t row = 0; row < i; ++row) entry.marks.push_back(row * 3);  // both stored forms occur
    if (i > 0) entry.oldest_mark_ms = 5;
    manifest.segments.push_back(entry);
  }
  // In a large segment, a few marks are stored as numbers and not as bits.
  if (segments > 1) {
    manifest.segments[0].row_count = 1000;
    manifest.segments[0].marks = {0, 7, 999};
    manifest.segments[0].oldest_mark_ms = 1;
  }
  return manifest;
}

void manifest_seeds() {
  store::Manifest empty;
  empty.database_id = kDatabase;
  for (const store::Manifest& manifest : {empty, seed_manifest(0), seed_manifest(1), seed_manifest(8)}) {
    SimFs disk(1);
    VW_CHECK(disk.create_folder("db").ok() && store::publish_manifest(disk, "db", manifest).ok());
    auto file = must(disk.open_read("db/MANIFEST"));
    add("manifest", pack(sections_of(std::move(file), {store::FileKind::kManifest, kDatabase, 0})));
  }
}

void vector_seeds() {
  ThreadPool pool(0);
  for (const uint8_t style : {uint8_t{0}, uint8_t{1}, uint8_t{2}, uint8_t{3}}) {
    for (const auto metric : {index::Metric::kCosine, index::Metric::kDot, index::Metric::kL2}) {
      VectorCase c{style == 1 ? 300U : 40U, 3, metric, style, 10, 50, 1000, style, style};
      const Vectors vectors = make_vectors(c);
      const index::CodeSet codes = index::CodeSet::build(vectors.set, pool);
      ByteWriter code_bytes;
      codes.write(code_bytes);
      ByteWriter graph_bytes;
      must(index::Graph::build(vectors.set, codes, {.links = 4, .build_effort = 20}, pool)).write(graph_bytes);
      ByteWriter numbers;
      for (const float number : vectors.numbers) numbers.put(number);
      const Section params{"params", c.write()};
      const Section code_part{"codes", code_bytes.take()};
      add("codes", pack({params, code_part}));
      add("codes", pack({params, code_part, {"vectors", numbers.take()}}));
      add("graph", pack({params, code_part, {"graph", graph_bytes.take()}}));
    }
  }
}

template <class T>
Bytes bytes_of(const T& value) {
  ByteWriter out;
  value.write(out);
  return out.take();
}
Bytes random_bytes(uint32_t seed, size_t count) {
  std::minstd_rand random(seed);
  Bytes out(count);
  for (uint8_t& byte : out) byte = static_cast<uint8_t>(random() >> 8);
  return out;
}

void text_seeds() {
  for (const uint32_t rows : {0U, 1U, 30U, 300U}) {
    std::vector<text::Counted> texts;
    for (uint32_t row = 0; row < rows; ++row) {
      const std::map<std::string, std::string> parts = seed_row(row).texts;
      const auto body = parts.find("body");
      texts.push_back(body == parts.end() ? text::Counted() : text::count_words(body->second));
    }
    ByteWriter params;
    params.put(static_cast<uint16_t>(rows));
    params.put_bytes(random_bytes(rows, 9));
    add("text_index", pack({{"params", params.take()}, {"words", bytes_of(text::SealedText::build(texts, kKey))}}));
  }
}

void field_seeds() {
  for (const store::IndexedField& field : fuzz_schema().fields) {
    std::vector<std::optional<filter::Value>> values;
    for (uint32_t row = 0; row < 40; ++row) {
      const filter::Object metadata = seed_row(row).metadata;
      const auto value = metadata.find(field.name);
      values.push_back(value == metadata.end() ? std::nullopt : std::optional(value->second));
    }
    if (field.name == "price") values.push_back(filter::Value{(int64_t{1} << 53) + 1});  // no float is equal
    const Bytes params = {static_cast<uint8_t>(field.type - 1), static_cast<uint8_t>(values.size()), 0};
    add("field_index", pack({{"params", params},
                             {"index", bytes_of(must(filter::FieldIndex::build(type_of(field), values)))},
                             {"rules", random_bytes(field.id, 60)}}));
  }
  ByteWriter bits;
  bits.put(uint16_t{13});
  bits.put_bytes(Bytes{0xFF, 0x05});
  add("fields", pack({{"list", bytes_of(sections::FieldList{{1, 2}, {3}, {}})}, {"bits", bits.take()}}));
  for (const uint32_t row : {0U, 1U, 5U, 30U}) {
    ByteWriter object;
    filter::write_object(object, seed_row(row).metadata);
    add("fields", pack({{"object", object.take()}, {"rules", random_bytes(row, 80)}}));
  }
}

void segment_seeds() {
  ThreadPool pool(0);
  const store::Schema schema = fuzz_schema();
  for (const uint32_t rows : {1U, 5U, 60U}) {
    SimFs disk(1);
    VW_CHECK(disk.create_folder("db").ok());
    store::SegmentEntry entry{kSegmentNumber, schema.collection, rows, 0, {}, {}, 0};
    entry.bytes = must(store::write_segment(disk, "db", kDatabase, kSegmentNumber, kKey, seed_content(schema, rows)));
    const auto segment = must(Segment::open(disk, "db", kDatabase, entry, schema, kKey));
    VW_CHECK(segment->check_all(schema).ok());
    auto file = must(disk.open_read("db/" + store::file_name(store::FileKind::kSegment, kSegmentNumber)));
    Sections sections = sections_of(std::move(file), {store::FileKind::kSegment, kDatabase, kSegmentNumber});
    sections.push_back({"@params", random_bytes(rows, 30)});
    for (const store::VectorField& field : schema.vectors) {
      sections.push_back({"@graph." + std::to_string(field.id), must(segment->build_graph(field.id, pool, nullptr))});
    }
    add("segment", pack(sections));
  }
}

Section group_of(const std::vector<Request>& requests) {
  ByteWriter out;
  out.put(static_cast<uint32_t>(requests.size()));
  for (const Request& request : requests) write_request(out, request);
  return {"group", out.take()};
}
void request_seeds() {
  const store::Schema schema = fuzz_schema();
  const auto rows = [&](uint32_t from, uint32_t to) {
    PutRows put{1, {}};
    for (uint32_t i = from; i < to; ++i) put.rows.push_back(must(prepare_row(schema, seed_row(i))).stored);
    return put;
  };
  store::Schema second = schema;  // a new collection
  second.collection = 2;
  second.name = "second";
  second.version = 52;
  store::Schema changed = schema;  // one field less, and one more
  changed.version = 53;
  changed.vectors.pop_back();
  changed.fields.push_back({9, "more", 2});
  changed.next_field_id = 10;
  PutRows other = rows(60, 62);
  other.collection = 2;
  add("requests", pack({group_of({rows(38, 44)})}));
  add("requests", pack({group_of({rows(0, 1), DeleteRows{1, {"row-0", "row-7"}}}), group_of({rows(0, 1)})}));
  add("requests", pack({group_of({DeleteRows{1, {"row-2"}}, SetSchema{second}, SetSchema{changed}}), group_of({other})}));
  add("requests", pack({group_of({rows(50, 51), DropCollection{1}}), {"file:00000092.wal", {}}, {"file:00000050.seg", {}}}));
  ByteWriter header;  // a new log that an open left behind: number, epoch, first group
  for (const uint64_t number : {91U, 9U, 5U}) header.put(number);
  add("requests", pack({group_of({rows(0, 1)}), {"header", header.take()}}));
  SimFs disk(1);
  VW_CHECK(disk.create_folder("db").ok());
  const uint64_t bytes = must(store::write_segment(disk, "db", kDatabase, kSegmentNumber, kKey, seed_content(schema, 40)));
  add("requests", pack({group_of({rows(0, 3)}), {"graph", base_graph(disk, "db", bytes)}}));
  VW_CHECK(store::publish_manifest(disk, "db", base_manifest(bytes)).ok());
  Sections manifest = sections_of(must(disk.open_read("db/MANIFEST")), {store::FileKind::kManifest, kDatabase, 0});
  manifest.push_back(group_of({rows(38, 44)}));
  add("requests", pack(manifest));
}

void word_seeds() {
  for (const char* text : {"Red blue, RED! x2 1.5", "\xC3\x89t\xC3\xA9 \xC5\x81\xC3\x93" "D\xC5\xB9 stra\xC3\x9F" "e",
                           "\xE4\xB8\xAD\xE6\x96\x87\xE5\xAD\x97 \xE3\x81\x8B\xE3\x81\xAA \xED\x95\x9C",
                           "e\xCC\x81" " \xE0\xA4\xA8\xE0\xA4\xAE \xE2\x80\x8D\xF0\x9F\x98\x80"}) {
    Bytes bytes = {0, 7};
    bytes.insert(bytes.end(), as_bytes(text).begin(), as_bytes(text).end());
    add("tokenizer", bytes);
    for (int i = 0; i < 4; ++i) bytes.insert(bytes.end(), bytes.begin() + 2, bytes.end());  // long words are cut
    bytes.erase(std::remove(bytes.begin() + 2, bytes.end(), uint8_t{' '}), bytes.end());
    add("tokenizer", bytes);
  }
}

// For the targets that make their own case from the bytes. Any bytes are a legal input.
void choice_seeds() {
  for (const char* target : {"log", "filter", "differential"}) {
    add(target, Bytes(200, 0));
    for (uint32_t seed = 1; seed <= 20; ++seed) add(target, random_bytes(seed, 30 * seed));
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: make_seeds <folder>\n";
    return 2;
  }
  container_seeds();
  manifest_seeds();
  vector_seeds();
  text_seeds();
  field_seeds();
  segment_seeds();
  request_seeds();
  word_seeds();
  choice_seeds();
  for (const auto& [target, inputs] : seeds) {
    const std::filesystem::path folder = std::filesystem::path(argv[1]) / target;
    std::filesystem::create_directories(folder);
    for (size_t i = 0; i < inputs.size(); ++i) {
      std::ofstream out(folder / std::to_string(i), std::ios::binary);
      out << as_text(inputs[i]);
      if (!out.flush()) return 1;
    }
    std::cout << target << ": " << inputs.size() << " seeds\n";
  }
  return 0;
}
