// Helpers for the tests of segments: sample content, a comparison, and a way to change one
// section of a file while all checksums stay right.
#pragma once

#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <functional>

#include "store/segment.h"
#include "store_test_files.h"

namespace vw::test {

using store::SegmentContent;
using store::SegmentReader;
using store::VectorColumn;

inline const HashKey kKey = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

// Text field 2 has a gap at every third row, text field 9 has no text at all. Vector field 1 is
// complete, vector field 4 has a vector for every second row, if that leaves at least one.
inline SegmentContent sample_content(uint32_t rows, uint64_t seed = 1) {
  std::mt19937_64 random(seed);
  SegmentContent c;
  VectorColumn all{3, {}, {}};
  VectorColumn some{2, {}, {}};
  c.texts[2];
  c.texts[9];
  for (uint32_t row = 0; row < rows; ++row) {
    c.ids.push_back("id-" + std::to_string(row * 7919 % 100003) + "-" + std::to_string(row));
    Bytes& metadata = c.metadata.emplace_back(random() % 40);
    for (uint8_t& byte : metadata) byte = static_cast<uint8_t>(random());
    if (row % 3 == 2) {
      c.texts[2].push_back(std::nullopt);
    } else {
      c.texts[2].push_back(std::string(random() % 50, static_cast<char>('a' + row % 26)));
    }
    c.texts[9].push_back(std::nullopt);
    for (int i = 0; i < 3; ++i) all.data.push_back(static_cast<float>(random() % 1000) / 7);
    if (row % 2 == 1) {
      some.rows.push_back(row);
      some.data.insert(some.data.end(), {static_cast<float>(row), -0.0F});
    }
  }
  c.vectors[1] = all;
  if (!some.rows.empty()) c.vectors[4] = some;
  c.extra["codes.1"] = pattern(100, seed);
  c.extra["empty"] = {};
  return c;
}

// Stops the program if the test runs longer. Work without an end is then a failed test with a name,
// and not a program that hangs.
class Watchdog {
 public:
  explicit Watchdog(unsigned seconds) {
    std::signal(SIGALRM, [](int) { std::abort(); });
    ::alarm(seconds);
  }
  ~Watchdog() { ::alarm(0); }
  Watchdog(const Watchdog&) = delete;
  Watchdog& operator=(const Watchdog&) = delete;
};

inline Result<uint64_t> write_sample(Fs& fs, const SegmentContent& content) {
  return store::write_segment(fs, "db", id16(1), 34, kKey, content);
}
inline Result<std::unique_ptr<SegmentReader>> open_sample(Fs& fs, const HashKey& key = kKey,
                                                          std::optional<uint64_t> expected_bytes = std::nullopt) {
  return SegmentReader::open(fs, "db", id16(1), 34, key, expected_bytes);
}

// Everything that open reads and checks.
inline void check_same_memory(const SegmentReader& reader, const SegmentContent& c) {
  REQUIRE(reader.row_count() == c.ids.size());
  std::vector<uint32_t> text_fields;
  for (const auto& [field, texts] : c.texts) text_fields.push_back(field);
  REQUIRE(reader.text_fields() == text_fields);
  for (uint32_t row = 0; row < reader.row_count(); ++row) {
    const bool same = reader.id(row) == c.ids[row] && reader.find(c.ids[row]) == row &&
                      std::ranges::equal(reader.metadata(row), c.metadata[row]);
    if (same) continue;  // a REQUIRE for each row costs more than the reader
    CAPTURE(row);
    REQUIRE(same);
  }
  for (const auto& [field, column] : c.vectors) {
    const VectorColumn* read = reader.vectors(field);
    REQUIRE(read != nullptr);
    REQUIRE(read->dim == column.dim);
    REQUIRE(read->rows == column.rows);
    REQUIRE(read->data.size() == column.data.size());
    // Bytes, not values: -0.0 equals 0.0, and NaN does not equal itself.
    REQUIRE((column.data.empty() || std::memcmp(read->data.data(), column.data.data(), 4 * column.data.size()) == 0));
  }
}

inline void check_same_content(const SegmentReader& reader, const SegmentContent& c) {
  check_same_memory(reader, c);
  // Each text costs the checksum of 64 KiB. The debug build compares every seventh text of a large segment.
  const uint32_t step = reader.row_count() > 1000 && seeds(7) < 7 ? 7 : 1;
  auto many = must(reader.open_texts());
  for (const auto& [field, texts] : c.texts) {
    for (uint32_t row = 0; row < reader.row_count(); row += step) {
      const auto text = reader.text(field, row);
      const auto same = many.text(field, row);
      if (text.ok() && text.value() == texts[row] && same.ok() && same.value() == texts[row]) continue;
      CAPTURE(field);
      CAPTURE(row);
      REQUIRE(must(reader.text(field, row)) == texts[row]);
      REQUIRE(must(many.text(field, row)) == texts[row]);
    }
  }
  for (const auto& [name, bytes] : c.extra) REQUIRE(must(reader.extra(name)) == bytes);
}

inline Bytes segment_bytes(const SegmentContent& content) {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  must(write_sample(fs, content));
  return *fs.content("db/00000034.seg");
}

// The file again, after `change` was called with the bytes of one section.
inline Bytes with_section(const Bytes& file, const std::string& name, const std::function<void(Bytes&)>& change) {
  OneFile disk(file);
  const ContainerReader reader = must(disk.open());
  REQUIRE(reader.has(name));
  Sections sections;
  for (const std::string& each : reader.names()) {
    sections.emplace_back(each, must(reader.read(each)));
    if (each == name) change(sections.back().second);
  }
  return container_bytes(sections);
}

}  // namespace vw::test
