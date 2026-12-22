// Measures check, backup and salvage on the real disk. Not part of a normal run:
// test_engine -tc="speed of the tools*" --no-skip
#include <chrono>
#include <functional>
#include <random>

#include "engine_test_machine.h"

namespace vw::test {
namespace {

constexpr uint32_t kDim = 384;
constexpr uint32_t kRows = 100'000;

void measure(const std::string& name, const std::function<void(int)>& work) {
  std::string times;
  for (int run = 0; run < 3; ++run) {
    const auto start = std::chrono::steady_clock::now();
    work(run);
    times += " " + std::to_string(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
  }
  MESSAGE(name, " in seconds, three runs:", times);
}

}  // namespace

TEST_CASE("speed of the tools: 100,000 rows with 384 numbers and 20 words" * doctest::skip()) {
  const TempFolder folder;
  const std::string source = join_path(folder.path(), "db");
  auto db = must(Database::open(real_env(), source, manual_options()));
  CollectionSpec spec = docs_spec();
  spec.vectors = {{"v", kDim, Metric::kCosine, ""}};
  must(db->create_collection(spec));
  std::mt19937_64 random(1);
  std::normal_distribution<float> number;
  for (uint32_t i = 0; i < kRows; i += 1000) {
    std::vector<Row> batch;
    for (uint32_t k = i; k < i + 1000; ++k) {
      Row row = numbered_row("row-" + std::to_string(k), static_cast<int>(k));
      row.vectors["v"].resize(kDim);
      for (float& value : row.vectors["v"]) value = number(random);
      for (int w = 0; w < 20; ++w) row.texts["body"] += " w" + std::to_string(random() % 50'000);
      batch.push_back(std::move(row));
    }
    must(db->put("docs", std::move(batch), Durability::kOs));
    if (i % 20'000 == 0) must(db->flush());
  }
  must(db->flush());
  measure("check", [&](int) { REQUIRE_OK(db->check()); });
  measure("backup", [&](int run) { REQUIRE_OK(db->backup(join_path(folder.path(), "copy" + std::to_string(run)))); });
  REQUIRE_OK(db->close());
  db.reset();
  measure("salvage", [&](int run) {
    CHECK(must(salvage(real_env(), source, join_path(folder.path(), "new" + std::to_string(run)))).rows == kRows);
  });
}

}  // namespace vw::test
