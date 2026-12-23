// The parts of a search answer that a random history does not reach: wrong requests, long lists,
// time limits, and rows that come during the search. docs/API.md section 5.
#include "engine/matching.h"
#include "engine_test_random.h"

using namespace vw;
using namespace vw::test;

namespace {

Status search_status(const World& world, const SearchRequest& request) {
  SimClock clock;
  return search_rows(*world.snapshot(), "docs", request, clock).status();
}
SearchResponse search(const World& world, const SearchRequest& request) {
  SimClock clock;
  return must(search_rows(*world.snapshot(), "docs", request, clock));
}
SearchRequest by_vector(std::vector<float> vector) {
  SearchRequest request;
  request.vector = std::move(vector);
  return request;
}
SearchRequest by_text(std::string text) {
  SearchRequest request;
  request.text = std::move(text);
  return request;
}

// Each question moves the time on by one millisecond, so a limit of n stops at the n-th question.
class CountingClock final : public Clock {
 public:
  uint64_t wall_ms() override { return now_; }
  uint64_t steady_ms() override { return now_++; }

 private:
  uint64_t now_ = 1000;
};

// `count` rows in several memtables and segments, with some deletes.
void fill(World& world, Chooser& choose, uint32_t count) {
  for (uint32_t part = 0; part < 4; ++part) {
    std::vector<TestRow> rows;
    for (uint32_t i = 0; i < count / 4; ++i) {
      rows.push_back(random_row(choose, world.schema(), "p" + std::to_string(part * 10'000 + i * 7 % 1000)));
    }
    world.put(rows);
    if (part < 3) world.flush();
    world.remove({rows[1].id, rows[5].id});
  }
}

}  // namespace

TEST_CASE("a wrong search request is refused, and the code says why") {
  World world(test_schema());
  world.put({{"a", {{1, {1, 0, 0, 0}}}, {{3, "red"}}, {}}});
  const std::vector<float> unit = {1, 0, 0, 0};
  const auto changed = [&](const std::function<void(SearchRequest&)>& change) {
    SearchRequest request = by_vector(unit);
    change(request);
    return search_status(world, request);
  };
  REQUIRE_OK(changed([](SearchRequest&) {}));
  REQUIRE_OK(changed([](SearchRequest& r) { r.k = 1000; r.effort = 4096; }));
  REQUIRE_OK(changed([](SearchRequest& r) { r.effort = 10; }));
  CHECK_CODE(search_status(world, SearchRequest()), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.k = 0; }), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.k = 1001; }), Code::kTooLarge);
  CHECK_CODE(changed([](SearchRequest& r) { r.effort = 9; }), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.effort = 4097; }), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.vector = std::vector<float>{1, 0, 0}; }), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.vector = std::vector<float>{0, 0, 0, 0}; }), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.vector->at(1) = std::nanf(""); }), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.vector_field = "v9"; }), Code::kNotFound);
  CHECK_CODE(changed([](SearchRequest& r) { r.vector_field = "body"; }), Code::kNotFound);
  CHECK_CODE(changed([](SearchRequest& r) { r.text_fields = {"v1"}; }), Code::kNotFound);
  CHECK_CODE(changed([](SearchRequest& r) { r.text = "..."; }), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.text = "red\xFF"; }), Code::kInvalidArgument);
  CHECK_CODE(changed([](SearchRequest& r) { r.filter = filter::Filter{filter::Op::kNot, "", {}, {}}; }), Code::kInvalidArgument);
  SimClock clock;
  CHECK_CODE(search_rows(*world.snapshot(), "other", by_vector(unit), clock).status(), Code::kNotFound);

  store::Schema bare = test_schema();
  bare.default_vector = 0;
  bare.texts.clear();
  World without(bare);
  CHECK_CODE(search_status(without, by_vector(unit)), Code::kInvalidArgument);
  CHECK_CODE(search_status(without, by_text("red")), Code::kInvalidArgument);
  SearchRequest named = by_vector(unit);
  named.vector_field = "v1";
  CHECK(search(without, named).hits.empty());
}

TEST_CASE("the query vector gets unit length for cosine, and the score is the cosine") {
  World world(test_schema());
  world.put({{"a", {{1, {0.5F, 0.5F, 0.5F, 0.5F}}}, {}, {}}, {"b", {{1, {1, 0, 0, 0}}}, {}, {}}});
  const SearchResponse found = search(world, by_vector({8, 0, 0, 0}));
  REQUIRE(found.hits.size() == 2);
  CHECK(found.hits[0].row.id == "b");
  CHECK(found.hits[0].score == 1.0F);
  CHECK(found.hits[1].score == 0.5F);
  CHECK(found.hits[1].vector_score == 0.5F);
  CHECK_FALSE(found.hits[1].text_score.has_value());
}

TEST_CASE("equal scores come in the order of the id bytes, over all sources, also at the cut") {
  World world(test_schema());
  // The smallest ids lie in the last source. Each source alone fills the answer.
  for (const char* prefix : {"a", "Z", "\xC3\xA9", "b"}) {
    std::vector<TestRow> rows;
    for (const char* tail : {"3", "1", "2", "10"}) rows.push_back({std::string(prefix) + tail, {{1, {1, 0, 0, 0}}}, {{3, "red"}}, {}});
    world.put(rows);
    if (prefix[0] != 'b') world.flush();
  }
  const auto ids = [](const SearchResponse& r) {
    std::vector<std::string> out;
    for (const SearchHit& hit : r.hits) out.push_back(hit.row.id);
    return out;
  };
  for (SearchRequest request : {by_vector({1, 0, 0, 0}), by_text("red")}) {
    request.k = 6;
    CHECK(ids(search(world, request)) == std::vector<std::string>{"Z1", "Z10", "Z2", "Z3", "a1", "a10"});
  }
}

TEST_CASE("hybrid search ranks 100 rows or 4k rows of each side, whichever is more") {
  const uint64_t first = seed_or(1);
  for (uint64_t seed = first; seed < first + 2; ++seed) {
    CAPTURE(seed);
    Chooser choose(seed);
    World world(test_schema());
    fill(world, choose, 1000);
    for (int run = 0; run < 12; ++run) {
      SearchRequest request = random_search(choose, world.schema());
      if (!request.vector) request.vector = random_vector(choose, world.schema().vectors[0]), request.vector_field = "v1";
      request.text = run % 2 == 0 ? "red e1234" : "blue";
      request.k = choose.of(std::vector<uint32_t>{1, 5, 25, 26, 40, 300});
      if (choose.one_in(2)) request.filter.reset();
      const SearchResponse expected = world.reference.search(world.schema(), world.seq(), request);
      REQUIRE(difference(search(world, request), expected) == "");
    }
  }
}

TEST_CASE("a name is unknown only if no visible row has it; null counts, a deleted row does not") {
  World world(test_schema());
  world.put({{"a", {{1, {1, 0, 0, 0}}}, {}, {{"empty", null_value()}}}, {"b", {}, {}, {{"gone", value(1)}}}});
  world.remove({"b"});
  SearchRequest request = by_vector({1, 0, 0, 0});
  filter::Filter any{filter::Op::kOr, "", {}, {}};
  for (const char* name : {"zz", "year", "empty", "gone", "zz", "Year"}) {
    any.children.push_back({filter::Op::kNe, name, {value(5)}, {}});
  }
  request.filter = any;
  CHECK(search(world, request).unknown_fields == std::vector<std::string>{"Year", "gone", "zz"});
}

TEST_CASE("after a stop in one source, no other source hides that rows are missing") {
  World world(test_schema());
  for (const char* id : {"a", "b", "c"}) {
    world.put({{id, {}, {}, {{"year", value(5)}}}});
    world.flush();
  }
  const filter::Filter in_all{filter::Op::kEq, "year", {value(5)}, {}};
  const auto matches = [&](int stop_at) {
    int questions = 0;
    const Matching found = must(match_rows(world.view(), world.seq(), in_all, [&] { return ++questions == stop_at; }));
    REQUIRE(found.sources.size() >= 3);
    CHECK(found.stopped == (questions >= stop_at));
    CHECK(questions <= stop_at);  // nobody asks again after a yes
    uint32_t count = 0;
    for (const SourceRows& source : found.sources) {
      count += source.matching.count();
      CHECK(source.matching.size() == source.rows);
      CHECK(source.visible.size() == source.rows);
    }
    CHECK((count == 3) == !found.stopped);
    return found.stopped;
  };
  int stop_at = 1;
  while (matches(stop_at)) ++stop_at;
  CHECK(stop_at > 3);  // each source asks at least once
}

TEST_CASE("1,000 unknown names cost one look at each row, and a stop names nobody") {
  World world(test_schema());
  std::vector<TestRow> rows;
  for (int i = 0; i < 400; ++i) {
    rows.push_back({"r" + std::to_string(i), {}, {}, {{"real", value(i)}, {"text", value(std::string(1000, 'x'))}}});
  }
  world.put(rows);
  world.flush();
  const auto look = [&](int names, int stop_at) {
    filter::Filter any{filter::Op::kOr, "", {}, {}};
    any.children.push_back({filter::Op::kExists, "real", {}, {}});
    for (int i = 0; i < names; ++i) any.children.push_back({filter::Op::kExists, "none" + std::to_string(i), {}, {}});
    const Matching matching = must(match_rows(world.view(), world.seq(), {}, {}));
    int questions = 0;
    const UnknownFields found = unknown_fields(world.view(), matching, any, [&] { return ++questions == stop_at; });
    CHECK(found.stopped == (stop_at > 0));
    CHECK(found.names.size() == (stop_at > 0 ? 0U : static_cast<size_t>(names)));
    return questions;
  };
  const int for_one = look(1, 0);
  CHECK(for_one > 3);
  CHECK(look(1000, 0) == for_one);
  for (int stop_at = 1; stop_at <= for_one; ++stop_at) look(3, stop_at);
}

TEST_CASE("rows without the vector are counted, and `expected` says how many could be hits") {
  World world(test_schema());
  world.put({{"a", {{1, {1, 0, 0, 0}}}, {}, {}}, {"b", {{2, {1, 1}}}, {{3, "red"}}, {}}, {"c", {}, {{3, "blue"}}, {}}});
  SearchResponse found = search(world, by_vector({1, 0, 0, 0}));
  CHECK(found.expected == 1);
  CHECK(found.rows_without_vector == 2);
  found = search(world, by_text("red"));
  CHECK(found.expected == 1);
  CHECK(found.rows_without_vector == 0);
  SearchRequest both = by_vector({1, 0, 0, 0});
  both.text = "red";
  found = search(world, both);
  CHECK(found.expected == 2);
  CHECK(found.rows_without_vector == 2);
  REQUIRE(found.hits.size() == 2);
  CHECK(found.hits[0].score == static_cast<float>(1.0 / 61));
}

TEST_CASE("after a time limit the answer holds only rows with their true scores, and says so") {
  const uint64_t seed = seed_or(1);
  CAPTURE(seed);
  Chooser choose(seed);
  World world(test_schema());
  fill(world, choose, 300);
  uint32_t stopped = 0;
  uint32_t finished = 0;
  for (int run = 0; run < 15; ++run) {
    SearchRequest request = random_search(choose, world.schema());
    request.k = 1000;
    const SearchResponse full = world.reference.search(world.schema(), world.seq(), request);
    std::map<std::string, SearchHit> known;
    for (const SearchHit& hit : full.hits) known[hit.row.id] = hit;
    for (uint32_t limit = 1; limit < 60; limit += 1 + limit / 6) {
      CAPTURE(limit);
      CountingClock clock;
      request.time_limit_ms = limit;
      const SearchResponse found = must(search_rows(*world.snapshot(), "docs", request, clock));
      if (!found.stopped_early) {
        REQUIRE(difference(found, full) == "");
        ++finished;
        continue;
      }
      ++stopped;
      REQUIRE_FALSE(found.exact);
      REQUIRE(found.expected >= full.expected);
      REQUIRE(found.hits.size() <= full.hits.size());
      for (size_t i = 0; i < found.hits.size(); ++i) {
        const SearchHit& hit = found.hits[i];
        REQUIRE(known.contains(hit.row.id));
        const SearchHit& wanted = known[hit.row.id];
        if (hit.vector_score) REQUIRE(near(hit.vector_score, wanted.vector_score));
        if (hit.text_score) REQUIRE(near(hit.text_score, wanted.text_score));
        if (i > 0) REQUIRE(found.hits[i - 1].score >= hit.score);
      }
    }
  }
  CHECK(stopped > 25);
  CHECK(finished > 10);
}

TEST_CASE("a filter that stops before its first match does not give an empty answer that looks complete") {
  World world(test_schema());
  world.put({{"a", {{2, {1, 0}}}, {}, {{"year", value(2020)}}}});
  SearchRequest request = by_vector({0, 0});
  request.vector_field = "v2";
  request.filter = filter::Filter{filter::Op::kEq, "year", {value(2020)}, {}};
  // The filter asks for the time first. No row is left then, so no later step asks again.
  request.time_limit_ms = 1;
  CountingClock clock;
  const SearchResponse found = must(search_rows(*world.snapshot(), "docs", request, clock));
  CHECK(found.hits.empty());
  CHECK(found.stopped_early);
  CHECK_FALSE(found.exact);
  CHECK(found.expected == 1);
}

TEST_CASE("a scan that stops in the middle of a memtable or a segment says so, and its counts are complete") {
  // A scan asks for the time after 4,096 rows, so this needs more of them.
  constexpr int kRows = 12'000;
  World world(test_schema());
  std::vector<TestRow> rows;
  for (int i = 0; i < kRows; ++i) rows.push_back({"r" + std::to_string(i), {{2, {static_cast<float>(i), 0}}}, {}, {}});
  SearchRequest request = by_vector({0, 0});
  request.vector_field = "v2";
  request.k = 1000;
  world.put(rows);
  for (const bool sealed : {false, true}) {
    CAPTURE(sealed);
    if (sealed) world.flush();
    uint32_t in_the_middle = 0;
    for (uint32_t limit = 1; limit < 8; ++limit) {
      CountingClock clock;
      request.time_limit_ms = limit;
      const SearchResponse found = must(search_rows(*world.snapshot(), "docs", request, clock));
      CHECK(found.expected == 1000);
      CHECK(found.exact != found.stopped_early);
      in_the_middle += found.stopped_early && !found.hits.empty() ? 1U : 0U;
      for (const SearchHit& hit : found.hits) REQUIRE("r" + std::to_string(static_cast<int>(-hit.score)) == hit.row.id);
    }
    CHECK(in_the_middle > 0);
  }
}

TEST_CASE("rows that come after the snapshot are not in a text search, though the lists hold them") {
  const store::Schema schema = test_schema();
  auto table = std::make_shared<Memtable>(kKey);
  set_metrics(*table, schema);
  auto view = std::make_shared<CollectionView>();
  view->schema = std::make_shared<store::Schema>(schema);
  view->totals.add(schema, *table, table->add(prepared({"old", {}, {{3, "red"}}, {}}), 1));
  view->sources = {table};
  Snapshot snapshot;
  snapshot.seq = 1;
  snapshot.collections["docs"] = view;
  for (int i = 0; i < 200; ++i) table->add(prepared({"new" + std::to_string(i), {}, {{3, "red red"}, {4, "red"}}, {}}), 2);
  SimClock clock;
  for (const bool one_field : {true, false}) {
    SearchRequest request = by_text("red");
    if (one_field) request.text_fields = {"body", "body"};
    const SearchResponse found = must(search_rows(snapshot, "docs", request, clock));
    REQUIRE(found.hits.size() == 1);
    CHECK(found.hits[0].row.id == "old");
    CHECK(found.expected == 1);
    CHECK(near(found.hits[0].score, static_cast<float>(std::log(1 + 0.5 / 1.5))));
  }
}
