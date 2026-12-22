// Measures merges and graph builds: time, real memory against the reserved share, and how long a
// stop takes. Not part of a normal run: test_engine -tc="speed*" --no-skip
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <random>
#include <thread>

#include "engine/graph_job.h"
#include "engine_test_heap.h"
#include "engine_test_machine.h"

using namespace vw;
using namespace vw::test;

namespace {

double seconds_of(const std::function<void()>& work) {
  const auto start = std::chrono::steady_clock::now();
  work();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// The largest growth of the heap while `work` runs, looked at every 20 milliseconds.
uint64_t peak_of(const std::function<void()>& work) {
  const uint64_t before = heap_in_use();
  std::atomic<bool> done{false};
  uint64_t peak = before;
  std::thread look([&] {
    while (!done) {
      peak = std::max(peak, heap_in_use());
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  });
  work();
  done = true;
  look.join();
  return peak - before;
}

Options large_options() {
  Options options = manual_options();
  options.graph_min_rows = 1000;
  options.memory_budget = uint64_t{8} << 30;
  options.flush_bytes = options.log_flush_bytes = uint64_t{1} << 40;
  return options;
}

void put_part(Database& db, uint32_t rows, int part, uint32_t dim) {
  std::mt19937 random(static_cast<uint32_t>(part));
  std::normal_distribution<float> normal;
  for (uint32_t done = 0; done < rows; done += 1000) {
    std::vector<Row> batch;
    for (uint32_t i = 0; i < 1000; ++i) {
      Row row{std::to_string(part) + "/" + std::to_string(done + i), {}, {}, {{"n", value(static_cast<int>(random() % 1000))}}};
      std::vector<float>& vector = row.vectors["v"];
      for (uint32_t d = 0; d < dim; ++d) vector.push_back(normal(random));
      std::string& text = row.texts["body"];
      for (int w = 0; w < 20; ++w) text += "w" + std::to_string(random() % 20'000) + " ";
      batch.push_back(std::move(row));
    }
    must(db.put("docs", std::move(batch), Durability::kOs));
  }
  must(db.flush());
}

constexpr uint32_t kPart = 12'000;

// A database on the real disk with eight segments that a merge can take.
struct Loaded {
  Loaded(uint32_t dim, int parts) {
    db = must(Database::open(real_env(), folder.path() + "/db", options));
    CollectionSpec spec = docs_spec();
    spec.vectors = {{"v", dim, Metric::kCosine, ""}};
    must(db->create_collection(spec));
    for (int part = 0; part < parts; ++part) put_part(*db, kPart, part, dim);
  }
  uint64_t file_bytes(const std::string& ending) const {
    uint64_t bytes = 0;
    for (const auto& file : std::filesystem::directory_iterator(folder.path() + "/db")) {
      if (file.path().string().ends_with(ending)) bytes += file.file_size();
    }
    return bytes;
  }
  TempFolder folder;
  Options options = large_options();
  std::shared_ptr<Database> db;
};

void measured_step(Database& db, const std::string& what, uint64_t reserved) {
  double seconds = 0;
  const uint64_t peak = peak_of([&] { seconds = seconds_of([&] { REQUIRE_OK(db.run_step(Step::kMergeBuild)); }); });
  MESSAGE(what << ": " << seconds << " s, real peak " << (peak >> 20) << " MiB, reserved " << (reserved >> 20) << " MiB");
}

}  // namespace

TEST_CASE("speed: a merge of 96,000 rows, and its memory" * doctest::skip()) {
  for (const uint32_t dim : {4U, 384U}) {
    Loaded m(dim, 8);
    measured_step(*m.db, std::to_string(dim) + " numbers, merge", m.file_bytes(".seg"));
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    CHECK(m.db->stats().collections.at("docs").segments == 1);
  }
}

TEST_CASE("speed: a graph of 12,000 rows, its memory, and a close during the build" * doctest::skip()) {
  for (const uint32_t dim : {4U, 384U}) {
    const std::string where = std::to_string(dim) + " numbers, ";
    Loaded m(dim, 1);
    measured_step(*m.db, where + "graph", uint64_t{kPart} * kGraphBuildBytes);
    REQUIRE_OK(m.db->close());
    m.options.manual = false;
    for (const int wait_ms : {100, 500}) {
      m.db.reset();
      m.db = must(Database::open(real_env(), m.folder.path() + "/db", m.options));
      std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
      const uint64_t graphs = m.db->stats().collections.at("docs").graphs;
      const double closing = seconds_of([&] { REQUIRE_OK(m.db->close()); });
      MESSAGE(where << "close " << wait_ms << " ms after the open: " << closing * 1000 << " ms, graphs then: " << graphs);
    }
  }
}
