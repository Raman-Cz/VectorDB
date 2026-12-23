// Long answers: the caller takes the rows one by one and can stop, or the answer has a limit.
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

// The limits for the rows that a call collects itself.
namespace {

// 20 rows whose metadata is small in the file and large in memory: a stored null has 1 byte.
struct LargeRows : DocsMachine {
  static constexpr int kRows = 20;
  LargeRows() {
    const filter::Value many{filter::List((size_t{4} << 20) / sizeof(filter::Value))};
    for (int i = 0; i < kRows; ++i) {
      Row row = numbered_row("r" + std::to_string(100 + i), i);
      row.metadata["many"] = many;
      must(db->put("docs", {row}));
      ids.push_back(row.id);
    }
  }
  std::vector<std::string> ids;
};

}  // namespace

TEST_CASE("a get or a search that needs more than 64 MiB is refused") {
  LargeRows m;
  const std::vector<std::string> few(m.ids.begin(), m.ids.begin() + 15);  // 60 MiB
  CHECK(must(m.db->get("docs", few, kAll)).rows.size() == 15);
  CHECK_CODE(m.db->get("docs", m.ids, kAll).status(), Code::kTooLarge);
  CHECK_CODE(m.db->get("docs", std::vector<std::string>(17, "r100"), kAll).status(), Code::kTooLarge);
  CHECK(must(m.db->get("docs", m.ids, {})).rows.size() == LargeRows::kRows);  // small without the parts

  SearchRequest search;
  search.vector = {{1, 0}};
  search.k = LargeRows::kRows;
  CHECK(must(m.db->search("docs", search)).hits.size() == LargeRows::kRows);
  search.include = kAll;
  CHECK_CODE(m.db->search("docs", search).status(), Code::kTooLarge);
  search.k = 15;
  CHECK(must(m.db->search("docs", search)).hits.size() == 15);

  // Whoever takes the rows one by one has its own limit.
  size_t taken = 0;
  must(m.db->get("docs", m.ids, kAll, [&](const Row&) { return ++taken > 0; }));
  CHECK(taken == LargeRows::kRows);
}

TEST_CASE("a page of a list ends at 64 MiB, and the next one goes on behind it") {
  LargeRows m;
  ListRequest request;
  request.include = kAll;
  std::vector<std::string> seen;
  std::vector<size_t> sizes;
  while (true) {
    const ListResult page = must(m.db->list("docs", request));
    REQUIRE_FALSE(page.rows.empty());
    CHECK(page.total == LargeRows::kRows);
    for (const Row& row : page.rows) seen.push_back(row.id);
    sizes.push_back(page.rows.size());
    if (!page.next) break;
    CHECK(*page.next == page.rows.back().id);
    request.after = *page.next;
  }
  CHECK(seen == m.ids);
  CHECK(sizes == std::vector<size_t>{16, 4});
}

TEST_CASE("the largest row that a database accepts fits into one answer") {
  DocsMachine m;
  Row row = numbered_row("a", 1);
  row.texts["body"] = std::string((size_t{4} << 20) - 1, 'x');
  size_t nulls = size_t{1} << 20;
  while (true) {
    row.metadata["many"] = filter::Value{filter::List(nulls)};
    const auto put = m.db->put("docs", {row});
    if (put.ok()) break;
    REQUIRE(put.status().code() == Code::kTooLarge);
    nulls -= 100;
  }
  CHECK(nulls > 1'000'000);
  const GetResult got = must(m.db->get("docs", {"a"}, kAll));
  CHECK(std::get<filter::List>(got.rows.at(0).metadata.at("many").data).size() == nulls);
}
