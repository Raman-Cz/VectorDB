// What a segment says it holds, against the real heap.
#include <algorithm>
#include <random>

#include "engine_test_heap.h"
#include "engine_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

struct Shape {
  std::string name;
  uint32_t rows;
  uint32_t dim;         // 0: no vector
  uint32_t words;       // in each text; 0: no text
  size_t metadata;      // bytes of one string
  uint32_t different;   // values of the declared field; 0: no value
  uint32_t copies;      // rows with the same vector
};

// The heap that one object takes. The allocator sometimes reuses a freed block that is much larger
// than needed (seen: 4,144 KiB for 2,578 KiB). Other tests of this program leave such blocks. So this
// makes twelve objects, keeps all of them, and takes the smallest growth.
double heap_of(const std::function<std::shared_ptr<Segment>()>& make) {
  std::vector<std::shared_ptr<Segment>> kept;
  uint64_t smallest = UINT64_MAX;
  for (int i = 0; i < 12; ++i) {
    const uint64_t before = heap_in_use();
    std::shared_ptr<Segment> made = make();
    smallest = std::min(smallest, heap_in_use() - before);
    kept.push_back(std::move(made));
  }
  return static_cast<double>(smallest);
}

void check_memory(const std::string& what, double real, uint64_t reported) {
  const auto said = static_cast<double>(reported);
  MESSAGE(what, ": real ", real / 1024, " KiB, reported ", said / 1024, " KiB, ratio ", said / real);
  CHECK(said >= real * 0.9 - 8192);
  CHECK(said <= real * 1.1 + 8192);
}

}  // namespace

TEST_CASE("a segment knows its memory within 10 percent of the real heap, with and without a graph") {
  if (heap_in_use() == 0) return;  // a sanitizer changes the heap
  const std::vector<Shape> shapes = {
      {"tiny rows", 50'000, 0, 0, 0, 0, 1},      {"declared field", 50'000, 0, 0, 0, 50'000, 1},
      {"few values", 50'000, 0, 0, 0, 5, 1},     {"vectors", 5'000, 64, 0, 20, 0, 1},
      {"short vectors", 20'000, 4, 0, 0, 0, 1},  {"equal vectors", 10'000, 32, 0, 0, 0, 50},
      {"texts", 5'000, 0, 60, 0, 0, 1},          {"documents", 4'000, 128, 40, 200, 100, 1},
  };
  for (const Shape& shape : shapes) {
    CAPTURE(shape.name);
    std::mt19937_64 random(3);
    std::normal_distribution<float> normal;
    store::Schema schema = test_schema();
    schema.vectors = {vector_field(1, "v", std::max(shape.dim, 1U), Metric::kDot)};
    ThreadPool pool(3);
    SimFs fs(1);
    REQUIRE_OK(fs.create_folder("db"));
    store::SegmentEntry entry;
    {
      Memtable table(kKey);
      set_metrics(table, schema);
      Pick pick{&table, {}};
      std::vector<float> vector(shape.dim);
      for (uint32_t i = 0; i < shape.rows; ++i) {
        TestRow row{"row-" + std::to_string(i), {}, {}, {}};
        if (i % shape.copies == 0) std::ranges::generate(vector, [&] { return normal(random); });
        if (shape.dim > 0) row.vectors[1] = vector;
        for (uint32_t w = 0; w < shape.words; ++w) row.texts[3] += "w" + std::to_string(random() % (1 + random() % 20'000)) + " ";
        if (shape.metadata > 0) row.metadata["m"] = value(std::string(shape.metadata, 'm'));
        if (shape.different > 0) row.metadata["tenant"] = value("tenant-" + std::to_string(random() % shape.different));
        pick.rows.push_back(table.add(prepared(row), 1));
      }
      entry = write_content(fs, 1, schema.collection, must(build_content(schema, {pick}, kKey, pool)));
    }
    const auto open = [&] { return must(Segment::open(fs, "db", kDatabase, entry, schema, kKey)); };
    const auto segment = open();
    check_memory(shape.name, heap_of(open), segment->memory_bytes());
    if (shape.dim == 0) continue;
    must(write_graph_file(fs, "db", kDatabase, 2, must(segment->build_graph(1, pool, nullptr))));
    const auto add_graph = [&] { return must(segment->with_graph(fs, "db", 1, 2)); };
    // The new object shares the rows, so only the graph is new.
    check_memory(shape.name + ", graph", heap_of(add_graph), add_graph()->memory_bytes() - segment->memory_bytes());
  }
}
