// Long answers: the caller takes the rows one by one and can stop.
#include "engine_test_machine.h"

using namespace vw;
using namespace vw::test;

namespace {

// Ten rows "r0" to "r9" in one segment. Every text is in the file, so each row costs a read.
struct TenRows : DocsMachine {
  TenRows() {
    for (int i = 0; i < 10; ++i) put("r" + std::to_string(i), i);
    REQUIRE_OK(db->flush().status());
  }
  // Takes `wanted` rows and then says that it has enough.
  TakeRow take(size_t wanted) {
    taken.clear();
    return [this, wanted](const Row& row) {
      taken.push_back(row.id);
      return taken.size() < wanted;
    };
  }
  std::vector<std::string> taken;
};

}  // namespace

TEST_CASE("a page that the caller ends early says where the next one starts") {
  TenRows m;
  ListRequest request;
  request.include = kAll;
  ListResult page = must(m.db->list("docs", request, m.take(3)));
  CHECK(m.taken == std::vector<std::string>{"r0", "r1", "r2"});
  CHECK(page.rows.empty());
  CHECK(page.next == "r2");
  CHECK(page.total == 10);

  request.after = "r6";
  page = must(m.db->list("docs", request, m.take(3)));  // it ends with the last row of all
  CHECK(m.taken == std::vector<std::string>{"r7", "r8", "r9"});
  CHECK_FALSE(page.next.has_value());

  request.after = "";
  request.limit = 3;
  page = must(m.db->list("docs", request, m.take(3)));  // both limits end it at the same row
  CHECK(page.next == "r2");
  page = must(m.db->list("docs", request, m.take(100)));
  CHECK(page.next == "r2");
}

TEST_CASE("after the caller has enough, the engine reads no further row") {
  TenRows m;
  ListRequest list;
  list.include = kAll;
  SearchRequest search;
  search.vector = {{1, 0}};
  search.include = kAll;
  std::vector<std::string> ids;
  for (int i = 0; i < 10; ++i) ids.push_back("r" + std::to_string(i));
  const auto reads_of = [&](const std::function<void()>& call) {
    const uint64_t before = m.fs.reads();
    call();
    return m.fs.reads() - before;
  };
  // Each call once completely and once with two rows.
  const uint64_t all = reads_of([&] { must(m.db->get("docs", ids, kAll, m.take(100))); });
  REQUIRE(all >= 10);
  CHECK(reads_of([&] { must(m.db->get("docs", ids, kAll, m.take(2))); }) == all / 5);
  CHECK(m.taken.size() == 2);
  CHECK(reads_of([&] { must(m.db->list("docs", list, m.take(2))); }) == all / 5);
  std::vector<float> scores;
  const auto two_hits = [&](const SearchHit& hit) {
    scores.push_back(hit.score);
    return scores.size() < 2;
  };
  SearchResponse found;
  CHECK(reads_of([&] { found = must(m.db->search("docs", search, two_hits)); }) == all / 5);
  CHECK(scores == std::vector<float>{9, 8});
  CHECK(found.hits.empty());
  CHECK(found.expected == 10);
}
