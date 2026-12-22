// The promise of a trusted graph: each row is found by its own vector (docs/DECISIONS.md D17).
#include "index_test_data.h"

using namespace vw;
using namespace vw::test;
using index::GraphParams;
using index::SearchOptions;
using index::SearchResult;

namespace {

// Rows whose own vector gives no hit with their score or a better one.
uint32_t lost_rows(const Built& built, uint32_t effort) {
  uint32_t lost = 0;
  const uint32_t dim = built.data.dim;
  for (uint32_t slot = 0; slot < built.data.count(); ++slot) {
    const float* row = built.data.set().at(slot);
    const std::vector<float> query(row, row + dim);
    const float score = plain_best({row, 1, dim, built.data.metric}, query, {}).front().score;
    const SearchResult found = built.search(query, effort);
    lost += found.hits.empty() || found.hits.front().score < score ? 1U : 0U;
  }
  return lost;
}

// One row in 33 belongs to one of 30 small groups, the others to one large group.
void small_groups(Numbers& numbers, uint32_t position, std::vector<double>& v) {
  const bool small = position % 33 == 0;
  Numbers centre(small ? 100 + position / 33 % 30 : 1);
  for (double& x : v) x = 5 * centre.normal() + (small ? 0.3 : 1.0) * numbers.normal();
}

}  // namespace

// The recall check asks random rows, so it meets the small groups only about 6 times in 200
// questions. An independent reviewer found that whole groups were lost without a sign.
TEST_CASE("rows of small groups are found by their own vector") {
  struct Size {
    Metric metric;
    uint32_t rows;
    GraphParams params;
  };
  // Without extra starts, this graph loses 20 rows.
  std::vector<Size> sizes = {{Metric::kDot, 2000, small_params()}};
#if defined(NDEBUG)
  // These lose 24, 35, 25 and 58 rows.
  for (const Metric metric : kMetrics) sizes.push_back({metric, 3000, small_params()});
  sizes.push_back({Metric::kDot, 10000, {}});
#endif
  for (const Size& size : sizes) {
    CAPTURE(name_of(size.metric));
    CAPTURE(size.rows);
    const Built built = build(make_data(small_groups, size.rows, 0, 32, size.metric, 1), size.params);
    CHECK(built.graph.trusted());
    CHECK(built.graph.extra_starts() > 0);  // otherwise this data shows nothing
    for (const uint32_t effort : {100U, 150U, 400U}) CHECK(lost_rows(built, effort) == 0);
  }
}

TEST_CASE("every row of a trusted graph is found by its own vector, whatever the data is") {
#if defined(NDEBUG)
  constexpr uint32_t kRows = 2000;
#else
  constexpr uint32_t kRows = 600;
#endif
  uint32_t trusted = 0;
  uint32_t starts = 0;
  for (const Shape& shape : {Shape(shapes::random), Shape(shapes::clustered), Shape(shapes::outlier_dimension),
                             Shape(shapes::constant_added), Shape(shapes::city), Shape(shapes::uneven_lengths),
                             Shape(shapes::many_ties), Shape(shapes::tiny), Shape(shapes::huge),
                             Shape(shapes::many_copies_of_one), Shape(shapes::sixty_vectors)}) {
    for (const Metric metric : kMetrics) {
      GraphParams params = small_params();
      params.links = 5;  // weak on purpose, so that the build has something to repair
      params.build_effort = 20;
      params.min_recall = 0;
      const Built built = build(make_data(shape, kRows, 0, 16, metric, seed_or(71)), params);
      if (!built.graph.trusted()) continue;
      ++trusted;
      starts += built.graph.extra_starts();
      CAPTURE(name_of(metric));
      CHECK(lost_rows(built, 100) == 0);
    }
  }
  CHECK(trusted >= 20);
  CHECK(starts > 0);
}

TEST_CASE("a complete walk meets every row, also those that no path from the entry reaches") {
  GraphParams weak;
  weak.links = 2;
  weak.build_effort = 3;
  for (const Metric metric : kMetrics) {
    const Built built = build(make_data(shapes::clustered, 1000, 0, 8, metric, seed_or(38)), weak);
    CAPTURE(name_of(metric));
    REQUIRE(built.graph.extra_starts() > 0);
    uint32_t missing = 0;
    for (uint32_t slot = 0; slot < 1000; ++slot) {
      Bitmap allowed(1000);
      allowed.set(slot);
      SearchOptions options;
      options.allowed = &allowed;
      const std::vector<float> query(built.data.set().at(slot), built.data.set().at(slot) + 8);
      const SearchResult result = built.search(query, 10, options);
      if (result.hits.size() != 1 || result.hits[0].slot != slot) ++missing;
    }
    CHECK(missing == 0);
  }
}

// One number of one row moves the mean so far that all codes become the same.
TEST_CASE("a graph whose codes say nothing is not trusted") {
  for (const Metric metric : {Metric::kDot, Metric::kL2}) {
    Data data = make_data(shapes::random, 2000, 0, 16, metric, seed_or(72));
    data.rows[77] = 1e17F;
    const Built built = build(std::move(data), small_params());
    CHECK_FALSE(built.graph.trusted());
  }
}
