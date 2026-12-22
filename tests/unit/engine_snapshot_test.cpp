// Edge cases of get, list and rows_that_match. The random histories test the ordinary answers.
#include "engine_test_random.h"

using namespace vw;
using namespace vw::test;

namespace {

std::vector<std::string> ids_of(const std::vector<Row>& rows) {
  std::vector<std::string> ids;
  for (const Row& row : rows) ids.push_back(row.id);
  return ids;
}

struct SmallWorld : World {
  SmallWorld();
};
SmallWorld::SmallWorld() : World(test_schema()) {
  put({{"b", {{1, {1, 0, 0, 0}}}, {{3, "red"}}, {{"tenant", value("t")}}}, {"a", {}, {}, {{"lang", value("en")}}}});
  flush();
  put({{"\xC3\xA9", {}, {}, {}}, {"B", {{2, {1, 1}}}, {}, {}}});
}

}  // namespace

TEST_CASE("get gives one answer for each id, in the order of the request, also for a repeated id") {
  const SmallWorld world;
  const auto get = [&](const std::vector<std::string>& ids) { return get_rows(*world.snapshot(), "docs", ids, {}); };
  const GetResult got = must(get({"b", "none", "B", "b", "none"}));
  CHECK(ids_of(got.rows) == std::vector<std::string>{"b", "B", "b"});
  CHECK(got.missing == std::vector<std::string>{"none", "none"});
  CHECK_CODE(get({"b", ""}).status(), Code::kInvalidArgument);
  CHECK_CODE(get({"b", "\xFF"}).status(), Code::kInvalidArgument);
  CHECK_CODE(get({"b", std::string(513, 'x')}).status(), Code::kTooLarge);
  CHECK(got.seq == 2);
  CHECK(must(get({})).rows.empty());
  CHECK(must(get(std::vector<std::string>(10'000, "a"))).rows.size() == 10'000);
  CHECK_CODE(get(std::vector<std::string>(10'001, "a")).status(), Code::kTooLarge);
  CHECK_CODE(get_rows(*world.snapshot(), "other", {"a"}, {}).status(), Code::kNotFound);
}

TEST_CASE("list goes through all pages in the order of the id bytes, and the last page has no next") {
  const SmallWorld world;
  ListRequest request;
  request.limit = 3;
  ListResult page = must(list_rows(*world.snapshot(), "docs", request));
  CHECK(ids_of(page.rows) == std::vector<std::string>{"B", "a", "b"});
  CHECK(page.next == "b");
  CHECK(page.total == 4);
  request.after = *page.next;
  page = must(list_rows(*world.snapshot(), "docs", request));
  CHECK(ids_of(page.rows) == std::vector<std::string>{"\xC3\xA9"});
  CHECK_FALSE(page.next.has_value());
  CHECK(page.total == 4);
  request.after = "a";
  request.limit = 2;  // exactly the rest
  CHECK_FALSE(must(list_rows(*world.snapshot(), "docs", request)).next.has_value());

  const auto code = [&](const std::function<void(ListRequest&)>& change) {
    ListRequest changed;
    change(changed);
    return list_rows(*world.snapshot(), "docs", changed).status();
  };
  REQUIRE_OK(code([](ListRequest& r) { r.limit = 10'000; }));
  CHECK_CODE(code([](ListRequest& r) { r.limit = 0; }), Code::kInvalidArgument);
  CHECK_CODE(code([](ListRequest& r) { r.limit = 10'001; }), Code::kTooLarge);
  CHECK_CODE(code([](ListRequest& r) { r.missing_vector = "v9"; }), Code::kNotFound);
  CHECK_CODE(code([](ListRequest& r) { r.filter = filter::Filter{filter::Op::kNot, "", {}, {}}; }), Code::kInvalidArgument);
}

TEST_CASE("a delete by filter may use declared fields only, on every level of the filter") {
  const SmallWorld world;
  const auto rows = [&](const filter::Filter& filter) { return rows_that_match(world.view(), world.seq(), filter); };
  const filter::Filter declared{filter::Op::kEq, "tenant", {value("t")}, {}};
  const filter::Filter undeclared{filter::Op::kEq, "lang", {value("en")}, {}};
  CHECK(must(rows(declared)).size() == 1);
  CHECK_CODE(rows(undeclared).status(), Code::kNotFound);
  CHECK_CODE(rows({filter::Op::kOr, "", {}, {declared, {filter::Op::kNot, "", {}, {undeclared}}}}).status(), Code::kNotFound);
  CHECK_CODE(rows({filter::Op::kNot, "", {}, {}}).status(), Code::kInvalidArgument);
}
