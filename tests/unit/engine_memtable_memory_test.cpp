// The numbers that the memory budget uses: what a row needs, and what a memtable says it holds.
#include <algorithm>
#include <cmath>
#include <random>

#include "engine_test_heap.h"
#include "engine_test_rows.h"

using namespace vw;
using namespace vw::test;

namespace {

struct Shape {
  std::string name;
  uint32_t rows;
  uint32_t dim;       // 0: no vector
  uint32_t words;     // in each text; 0: no text
  uint32_t different; // how many different words exist
  size_t metadata;    // bytes of one string
  uint32_t ids;       // how many different ids exist
};

PreparedRow make_row(const Shape& shape, std::mt19937_64& random, uint32_t number) {
  TestRow row{"row-" + std::to_string(number % shape.ids), {}, {}, {}};
  if (shape.dim > 0) row.vectors[1] = std::vector<float>(shape.dim, 1.0F);
  std::string text;
  for (uint32_t i = 0; i < shape.words; ++i) {
    // Word i has a share of about 1 / i, as in natural text.
    const double pick = std::exp(static_cast<double>(random() % 1000) / 1000 * std::log(shape.different));
    text += "w" + std::to_string(static_cast<uint64_t>(pick)) + (random() % 9 == 0 ? std::string(30, 'x') : "") + " ";
  }
  if (shape.words > 0) row.texts[2] = text;
  if (shape.metadata > 0) row.metadata["m"] = value(std::string(shape.metadata, 'm'));
  return prepared(row);
}

const std::vector<Shape> kShapes = {
    {"tiny rows", 20'000, 0, 0, 1, 0, 20'000},      {"one id again and again", 20'000, 2, 0, 1, 8, 1},
    {"vectors of 384", 5'000, 384, 0, 1, 40, 5'000}, {"vectors of 8,192", 300, 8192, 0, 1, 0, 300},
    {"short texts", 10'000, 0, 8, 5'000, 20, 10'000}, {"long texts", 1'000, 0, 800, 50'000, 20, 1'000},
    {"new words only", 3'000, 0, 40, 100'000'000, 0, 3'000}, {"large metadata", 500, 3, 5, 100, 60'000, 500},
    {"documents", 5'000, 384, 100, 30'000, 200, 5'000}, {"few rows", 3, 384, 20, 100, 50, 3},
};

}  // namespace

TEST_CASE("the shares of the rows cover what a memtable takes, after every row") {
  for (const Shape& shape : kShapes) {
    CAPTURE(shape.name);
    std::mt19937_64 random(7);
    Memtable table(kKey);
    if (shape.dim > 0) table.set_metric(1, Metric::kDot, shape.dim);
    const uint64_t empty = table.memory_bytes();
    uint64_t shares = 0;
    std::map<std::string, uint32_t> newest;
    for (uint32_t i = 0; i < std::max(shape.rows / 4, 3U); ++i) {
      PreparedRow row = make_row(shape, random, i);
      shares += Memtable::memory_needed(row);
      const std::string id = row.stored.id;
      if (newest.contains(id)) table.mark(newest[id], i + 1);
      newest[id] = table.add(std::move(row), i + 1);
      REQUIRE(table.memory_bytes() <= empty + shares);
    }
    MESSAGE(shape.name, ": ", table.memory_bytes() / 1024, " KiB, the shares are ", shares / 1024, " KiB");
  }
}

TEST_CASE("a memtable knows its memory within 10 percent of the real heap") {
  if (heap_in_use() == 0) return;  // a sanitizer changes the heap
  for (const Shape& shape : kShapes) {
    std::mt19937_64 random(7);
    std::vector<PreparedRow> rows;
    for (uint32_t i = 0; i < shape.rows; ++i) rows.push_back(make_row(shape, random, i));
    const uint64_t before = heap_in_use();
    Memtable table(kKey);
    if (shape.dim > 0) table.set_metric(1, Metric::kDot, shape.dim);
    for (uint32_t i = 0; i < shape.rows; ++i) {
      if (i >= shape.ids) table.mark(i - shape.ids, i + 1);  // the ids come again in the same order
      table.add(rows[i], i + 1);
    }
    const auto real = static_cast<double>(heap_in_use() - before);
    const auto said = static_cast<double>(table.memory_bytes());
    MESSAGE(shape.name, ": real ", real / 1024, " KiB, reported ", said / 1024, " KiB, ratio ", said / real);
    CHECK(said >= real * 0.9 - 8192);
    CHECK(said <= real * 1.1 + 8192);
  }
}
