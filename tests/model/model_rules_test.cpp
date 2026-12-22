// The model against values that were worked out by hand from docs/API.md. A model with a mistake
// would report the engine for being right.
#include <cmath>

#include "model/compare.h"
#include "model/model.h"
#include "model/words.h"
#include "test_util.h"

using namespace vw;
using namespace vw::model;
using filter::Filter;
using filter::Op;
using filter::Value;
using Words = std::vector<std::string>;

namespace {

bool one(Op op, const Value& stored, const Value& asked) { return passes({op, "f", {asked}, {}}, {{"f", stored}}); }
Value whole(int64_t number) { return {number}; }
Value real(double number) { return {number}; }
Value text(const char* value) { return {std::string(value)}; }

Model small_world() {
  Model model;
  model.create_collection({"c",
                           {{"v", 2, index::Metric::kDot, ""}, {"w", 2, index::Metric::kL2, ""}},
                           "v",
                           {"body", "title"},
                           {{"year", filter::FieldType::kInt}}});
  model.put("c", {{"a", {{"v", {1, 0}}}, {{"body", "hello world"}}, {{"year", whole(2020)}}},
                  {"b", {{"v", {2, 0}}, {"w", {3, 4}}}, {{"body", "hello"}, {"title", "World"}}, {{"year", whole(2021)}}},
                  {"d", {{"v", {2, 0}}}, {}, {{"other", {nullptr}}}},
                  {"c", {}, {{"body", "nothing here"}}, {}}});
  return model;
}

SearchRequest near(std::vector<float> vector, std::string field = "") {
  SearchRequest request;
  request.vector = std::move(vector);
  request.vector_field = std::move(field);
  return request;
}

SearchRequest about(std::string words) {
  SearchRequest request;
  request.text = std::move(words);
  return request;
}

SearchResponse answer_of(const std::vector<std::pair<std::string, float>>& hits, uint64_t without) {
  SearchResponse response;
  for (const auto& [id, score] : hits) response.hits.push_back({{id, {}, {}, {}}, score, score, std::nullopt});
  response.expected = hits.size();
  response.rows_without_vector = without;
  return response;
}

}  // namespace

TEST_CASE("filter rules follow the table in the API") {
  CHECK(one(Op::kEq, whole(1), real(1.0)));
  CHECK_FALSE(one(Op::kEq, whole(9007199254740993), real(9007199254740992.0)));
  CHECK(one(Op::kGt, whole(9007199254740993), real(9007199254740992.0)));
  CHECK(one(Op::kLt, whole(INT64_MAX), real(9223372036854775808.0)));
  CHECK_FALSE(one(Op::kEq, {true}, whole(1)));
  CHECK(one(Op::kNe, {true}, whole(1)));
  CHECK_FALSE(one(Op::kLt, {false}, whole(1)));
  CHECK(one(Op::kLt, text("B"), text("a")));
  CHECK_FALSE(one(Op::kLt, text("1"), whole(2)));
  CHECK(one(Op::kEq, {nullptr}, {nullptr}));
  CHECK(one(Op::kContains, {filter::List{whole(1), text("x")}}, real(1.0)));
  CHECK_FALSE(one(Op::kEq, {filter::List{whole(1)}}, whole(1)));
  CHECK(one(Op::kEq, {filter::Object{{"a", whole(1)}}}, {filter::Object{{"a", real(1)}}}));
  const filter::Object empty;
  CHECK(passes({Op::kNe, "f", {whole(1)}, {}}, empty));
  CHECK_FALSE(passes({Op::kEq, "f", {{nullptr}}, {}}, empty));
  CHECK_FALSE(passes({Op::kGte, "f", {whole(1)}, {}}, empty));
  CHECK(passes({Op::kNot, "", {}, {{Op::kGte, "f", {whole(1)}, {}}}}, empty));
  CHECK_FALSE(passes({Op::kExists, "f", {}, {}}, {{"f", {nullptr}}}));
}

TEST_CASE("texts are split into words as the design says") {
  CHECK(words_in("Error E1234, 404!") == Words{"error", "e1234", "404"});
  CHECK(words_in("CAF\xC3\x89 hello-world") == Words{"caf\xC3\xA9", "hello", "world"});
  CHECK(words_in("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E") ==
        Words{"\xE6\x97\xA5\xE6\x9C\xAC", "\xE6\x9C\xAC\xE8\xAA\x9E"});
  CHECK(words_in("\xE6\x97\xA5") == Words{"\xE6\x97\xA5"});
  CHECK(words_in("?! \xF0\x9F\x99\x82").empty());
  CHECK_FALSE(is_utf8("\xC0\xAF"));
  CHECK_FALSE(is_utf8("\xED\xA0\x80"));
  CHECK_FALSE(is_utf8("ab\xE6\x97"));
  CHECK(is_utf8("\xF0\x9F\x99\x82"));
}

TEST_CASE("a keyword score adds the BM25 scores of the fields") {
  const Model model = small_world();
  // body: 3 texts of 2, 1 and 2 words, "world" in one of them. ln(1 + 2.5 / 1.5) = 0.980829,
  // average 5 / 3, so 2.2 / (1 + 1.2 * (0.25 + 0.75 * 2 / (5 / 3))) = 0.924370.
  // title: 1 text of 1 word. ln(1 + 0.5 / 1.5) = 0.287682, and 2.2 / 2.2 = 1.
  const SearchAnswer both = model.search("c", about("world"));
  REQUIRE(both.by_text->size() == 2);
  CHECK(both.by_text->at(0).id == "a");
  CHECK(both.by_text->at(0).score == doctest::Approx(0.980829 * 0.924370).epsilon(1e-5));
  CHECK(both.by_text->at(1).id == "b");
  CHECK(both.by_text->at(1).score == doctest::Approx(0.287682).epsilon(1e-5));
  SearchRequest in_title = about("World world");
  in_title.text_fields = {"title"};
  CHECK(model.search("c", in_title).matches == 1);
  // The filter does not change the statistics.
  SearchRequest filtered = about("world");
  filtered.filter = Filter{Op::kEq, "year", {whole(2020)}, {}};
  CHECK(model.search("c", filtered).by_text->at(0).score == both.by_text->at(0).score);
}

TEST_CASE("a search counts what it cannot find") {
  const Model model = small_world();
  SearchRequest request = near({1, 1});
  request.k = 2;
  request.filter = Filter{Op::kNe, "never", {whole(1)}, {}};
  const SearchAnswer found = model.search("c", request);
  CHECK(found.matches == 3);
  CHECK(found.expected == 2);
  CHECK(found.rows_without_vector == 1);
  CHECK(found.unknown_fields == Words{"never"});
  CHECK(found.by_vector->at(0).id == "b");  // equal scores by id
  CHECK(found.by_vector->at(1).id == "d");
  request.filter = Filter{Op::kExists, "other", {}, {}};  // a row has this field, but its value is null
  CHECK(model.search("c", request).unknown_fields.empty());
  const SearchAnswer far = model.search("c", near({0, 0}, "w"));
  CHECK(far.by_vector->at(0).score == -5);
}

TEST_CASE("the last row with an id wins, and counts are per id") {
  Model model = small_world();
  const WriteAnswer put = model.put("c", {{"n", {}, {}, {{"x", whole(1)}}}, {"a", {}, {}, {}}, {"n", {}, {}, {{"x", whole(2)}}}});
  CHECK(put.counts.inserted == 1);
  CHECK(put.counts.replaced == 1);
  CHECK(same_value(model.find("c")->rows.at("n")->metadata.at("x"), whole(2)));
  CHECK(model.find("c")->rows.at("a")->vectors.empty());
  const WriteAnswer set = model.set("c", {{"b", {{"w", std::nullopt}}, {}, {{"year", std::nullopt}}}, {"zz", {}, {}, {}}});
  CHECK(set.counts.changed == 1);
  CHECK(set.counts.missing == Words{"zz"});
  CHECK(model.find("c")->rows.at("b")->vectors.size() == 1);
  CHECK(model.find("c")->rows.at("b")->texts.size() == 2);
  CHECK(model.remove("c", {"a", "a", "zz"}).counts.deleted == 1);
}

TEST_CASE("a new vector field with an old name starts empty") {
  Model model = small_world();
  SchemaChange drop_v;
  drop_v.drop_vector = "v";
  SchemaChange prefer_w;
  prefer_w.default_vector = "w";
  SchemaChange add_v;
  add_v.add_vector = VectorFieldSpec{"v", 3, index::Metric::kL2, ""};
  CHECK(model.change_schema("c", drop_v).errors == Codes{Code::kInvalidArgument});
  CHECK(model.change_schema("c", prefer_w).errors == Codes{Code::kInvalidArgument});
  prefer_w.force = true;
  CHECK(model.change_schema("c", prefer_w).changed);
  CHECK(model.change_schema("c", drop_v).changed);
  CHECK(model.change_schema("c", add_v).changed);
  const SearchAnswer none = model.search("c", near({1, 1, 1}, "v"));
  CHECK(none.matches == 0);
  CHECK(none.rows_without_vector == 4);
}

TEST_CASE("the comparison accepts rounding and nothing else") {
  const Model model = small_world();
  SearchRequest request = near({1, 1});
  request.k = 2;
  const SearchAnswer want = model.search("c", request);
  const ModelCollection& rows = *model.find("c");
  const auto difference = [&](const SearchResponse& got) { return difference_in_search(want, request, rows, got); };
  CHECK(difference(answer_of({{"b", 2}, {"d", 2}}, 1)) == "");
  CHECK(difference(answer_of({{"b", 2.000001F}, {"d", 2.000001F}}, 1)) == "");
  CHECK(difference(answer_of({{"d", 2}, {"b", 2}}, 1)) != "");            // equal scores in the wrong order
  CHECK(difference(answer_of({{"d", 2.000001F}, {"b", 2}}, 1)) != "");    // equal vectors with two scores
  CHECK(difference(answer_of({{"b", 2}, {"a", 1}}, 1)) != "");            // a better row is missing
  CHECK(difference(answer_of({{"b", 2.1F}, {"d", 2.1F}}, 1)) != "");      // a wrong score
  CHECK(difference(answer_of({{"b", 2}}, 1)) != "");                      // too few rows
  CHECK(difference(answer_of({{"b", 2}, {"d", 2}}, 0)) != "");            // a wrong count
  SearchResponse graph = answer_of({{"b", 2}, {"a", 1}}, 1);
  graph.exact = false;
  graph.method = Method::kGraph;
  CHECK(difference(graph) == "");  // a graph may miss a row, but it must say so
}
