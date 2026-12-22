// Measures find_rows. Not part of a normal run: test_filter -tc="speed*" --no-skip
#include <algorithm>
#include <chrono>
#include <random>

#include "filter/filter.h"
#include "test_util.h"

using namespace vw;
using namespace vw::filter;

TEST_CASE("speed: find_rows on 1,000,000 rows" * doctest::skip()) {
  constexpr uint32_t kRows = 1'000'000;
  std::mt19937_64 random(1);
  std::vector<Bytes> stored(kRows);
  std::vector<std::optional<Value>> tenants(kRows);
  for (uint32_t row = 0; row < kRows; ++row) {
    tenants[row] = Value{"tenant-" + std::to_string(random() % 100)};
    const Object object = {{"lang", {"en"}}, {"source", {"import"}}, {"tenant", *tenants[row]},
                           {"year", {static_cast<int64_t>(1990 + random() % 40)}}};
    ByteWriter out;
    write_object(out, object);
    stored[row] = out.take();
  }
  const FieldIndex index = FieldIndex::build(FieldType::kString, tenants);
  const auto read = [&](uint32_t row) { return ByteSpan(stored[row]); };
  const auto measure = [&](const char* name, const Filter& filter, const std::map<std::string, const FieldIndex*>& indexes) {
    std::vector<double> times;
    uint32_t matches = 0;
    for (int run = 0; run < 15; ++run) {
      const auto start = std::chrono::steady_clock::now();
      matches = test::must(find_rows(filter, kRows, indexes, read)).count();
      times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    std::sort(times.begin(), times.end());
    MESSAGE(std::string(name), ": median ", times[7], " ms, best ", times[0], " ms, worst ", times[14], " ms, ", matches, " rows");
  };
  const Filter tenant = {Op::kEq, "tenant", {{"tenant-7"}}, {}};
  const Filter year = {Op::kGte, "year", {{2020}}, {}};
  measure("one indexed field, eq", tenant, {{"tenant", &index}});
  measure("the same field without an index", tenant, {});
  measure("one field without an index, gte", year, {});
  measure("indexed and unindexed in one 'and'", {Op::kAnd, "", {}, {year, tenant}}, {{"tenant", &index}});
}
