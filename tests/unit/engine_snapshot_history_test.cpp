// Random histories: every read at every old seq must give the answer of the reference.
#include "engine_test_random.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr Include kAll = {true, true, true};

void check_rows(const World& world, const Snapshot& snapshot, uint32_t ids) {
  const CollectionView& view = *snapshot.collections.at("docs");
  std::vector<std::string> wanted;
  std::vector<std::string> missing;
  std::vector<Row> rows;
  for (uint32_t i = 0; i < ids; ++i) {
    Chooser one(i);
    wanted.push_back(random_id(one, ids));
    if (const Version* version = world.reference.find(wanted.back(), snapshot.seq)) {
      rows.push_back(plain_row(*view.schema, *version, kAll));
    } else {
      missing.push_back(wanted.back());
    }
  }
  const GetResult got = must(get_rows(snapshot, "docs", wanted, kAll));
  REQUIRE(got.missing == missing);
  REQUIRE(got.rows.size() == rows.size());
  for (size_t i = 0; i < rows.size(); ++i) REQUIRE(difference(got.rows[i], rows[i]) == "");
  REQUIRE(view.totals.rows == world.reference.visible(snapshot.seq).size());
}

void check_questions(Chooser& choose, const World& world, const Snapshot& snapshot, uint32_t ids) {
  const CollectionView& view = *snapshot.collections.at("docs");
  const store::Schema& schema = *view.schema;
  const ListRequest list = random_list(choose, schema, ids);
  REQUIRE(difference(must(list_rows(snapshot, "docs", list)), world.reference.list(schema, snapshot.seq, list)) == "");

  const SearchRequest search = random_search(choose, schema);
  SimClock clock;
  REQUIRE(difference(must(search_rows(snapshot, "docs", search, clock)), world.reference.search(schema, snapshot.seq, search)) == "");

  const filter::Filter filter = random_filter(choose, true);
  std::set<std::string> found;
  for (const RowPlace& place : must(rows_that_match(view, snapshot.seq, filter))) {
    REQUIRE(found.emplace(view.sources[place.source]->id(place.row)).second);
  }
  std::set<std::string> expected;
  for (const Version* v : world.reference.matching(snapshot.seq, filter)) expected.insert(v->row.id);
  REQUIRE(found == expected);
}

}  // namespace

TEST_CASE("random histories: reads at every old seq equal the reference") {
  const uint64_t first = seed_or(1);
  for (uint64_t seed = first; seed < first + 20; ++seed) {
    CAPTURE(seed);
    Chooser choose(seed);
    World world(test_schema());
    std::vector<std::shared_ptr<const Snapshot>> snapshots = {world.snapshot()};
    const uint32_t ids = 4 + choose.below(20);
    for (int step = 0; step < 60; ++step) {
      random_step(choose, world, ids);
      REQUIRE(world.view().totals == world.counted());
      snapshots.push_back(world.snapshot());
      check_rows(world, *snapshots.back(), ids);
      check_questions(choose, world, *choose.of(snapshots), ids);
    }
    for (const auto& snapshot : snapshots) check_rows(world, *snapshot, ids);
    world.reopen_segments();
    check_rows(world, *world.snapshot(), ids);
    for (size_t i = 0; i < world.segments(); ++i) REQUIRE_OK(world.segment(i).check_all(world.schema()));
  }
}
