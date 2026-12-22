// Measures writing and opening on the real disk. Not part of a normal run:
// test_engine -tc="speed*" --no-skip
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <random>
#include <thread>

#include "engine_test_machine.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint32_t kDim = 384;

double seconds_of(const std::function<void()>& work) {
  const auto start = std::chrono::steady_clock::now();
  work();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

CollectionSpec speed_spec() {
  CollectionSpec spec = docs_spec();
  spec.vectors = {{"v", kDim, Metric::kCosine, ""}};
  return spec;
}

// A row as in a small search app: 384 numbers, a text of 20 words, one number.
Row speed_row(const std::string& id, std::mt19937& random) {
  std::normal_distribution<float> normal;
  Row row{id, {}, {}, {{"n", value(static_cast<int>(random() % 1000))}}};
  std::vector<float>& vector = row.vectors["v"];
  for (uint32_t i = 0; i < kDim; ++i) vector.push_back(normal(random));
  std::string& text = row.texts["body"];
  for (int i = 0; i < 20; ++i) text += "w" + std::to_string(random() % 20'000) + " ";
  return row;
}

struct RealFolder {
  explicit RealFolder(Options the_options = {}) : options(the_options) { open(); }
  void open() {
    db.reset();
    db = must(Database::open(real_env(), folder.path() + "/db", options));
  }
  TempFolder folder;
  Options options;
  std::shared_ptr<Database> db;
};

double writes_per_second(int writers, Durability level) {
  RealFolder f;
  must(f.db->create_collection(speed_spec()));
  constexpr double kSeconds = 3;
  std::atomic<uint64_t> writes{0};
  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;
  for (int w = 0; w < writers; ++w) {
    threads.emplace_back([&, w] {
      std::mt19937 random(static_cast<uint32_t>(w));
      const Row row = speed_row("", random);
      for (int i = 0; !stop; ++i) {
        Row next = row;
        next.id = std::to_string(w) + "/" + std::to_string(i);
        std::vector<Row> rows;
        rows.push_back(std::move(next));
        if (!f.db->put("docs", std::move(rows), level).ok()) return;
        ++writes;
      }
    });
  }
  const double seconds = seconds_of([&] {
    std::this_thread::sleep_for(std::chrono::duration<double>(kSeconds));
    stop = true;
    for (std::thread& thread : threads) thread.join();
  });
  REQUIRE_FALSE(f.db->stats().read_only);
  return static_cast<double>(writes) / seconds;
}

}  // namespace

TEST_CASE("speed: puts of one row" * doctest::skip()) {
  for (const int writers : {1, 8, 64}) {
    const double speed = writes_per_second(writers, Durability::kDisk);
    MESSAGE("disk, " << writers << " writers: " << speed << " writes per second");
  }
  const double speed = writes_per_second(1, Durability::kOs);
  MESSAGE("os, 1 writer: " << speed << " writes per second");
}

TEST_CASE("speed: load 100,000 rows of 384 numbers" * doctest::skip()) {
  RealFolder f;
  must(f.db->create_collection(speed_spec()));
  std::mt19937 random(1);
  double puts = 0;
  for (int batch = 0; batch < 100; ++batch) {
    std::vector<Row> rows;
    for (int i = 0; i < 1000; ++i) rows.push_back(speed_row(std::to_string(batch) + "/" + std::to_string(i), random));
    puts += seconds_of([&] { must(f.db->put("docs", std::move(rows))); });
  }
  const double flush = seconds_of([&] { must(f.db->flush()); });
  const Stats stats = f.db->stats();
  MESSAGE("100 puts of 1,000 rows: " << puts << " s, last flush: " << flush << " s, segments: "
                                     << stats.collections.at("docs").segments << ", memory: " << (stats.memory_used >> 20) << " MiB");
  const double open = seconds_of([&] { f.open(); });
  MESSAGE("close, and open with an empty log: " << open << " s");
  CHECK(f.db->stats().collections.at("docs").rows == 100'000);
}

TEST_CASE("speed: open with 256 MiB of log" * doctest::skip()) {
  Options options;
  options.flush_bytes = options.log_flush_bytes = uint64_t{1} << 40;
  RealFolder f(options);
  must(f.db->create_collection(speed_spec()));
  std::mt19937 random(1);
  uint64_t log_bytes = 0;
  int rows_written = 0;
  while (log_bytes < (uint64_t{256} << 20)) {
    std::vector<Row> rows;
    for (int i = 0; i < 1000; ++i) rows.push_back(speed_row(std::to_string(rows_written++), random));
    must(f.db->put("docs", std::move(rows), Durability::kOs));
    log_bytes = 0;
    for (const auto& file : std::filesystem::directory_iterator(f.folder.path() + "/db")) {
      if (file.path().extension() == ".wal") log_bytes += file.file_size();
    }
  }
  REQUIRE_OK(f.db->close());
  f.db.reset();
  const double open = seconds_of([&] { f.open(); });
  MESSAGE("open with " << (log_bytes >> 20) << " MiB of log, " << rows_written << " rows: " << open << " s");
  CHECK(f.db->stats().recovery.replayed_requests > 100);
}
