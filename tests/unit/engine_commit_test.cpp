// Requests of one caller, in manual mode.
#include <algorithm>

#include "engine_test_machine.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("a new folder gives an empty database, and rows come back as they were put") {
  Machine m;
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db).empty());
  CHECK(m.db->stats().seq == 0);
  CHECK(must(m.db->create_collection(docs_spec())) == 1);
  Row row = numbered_row("a", 7);
  row.metadata["free"] = value("any");
  const WriteResult result = must(m.db->put("docs", {row, numbered_row("b", 8)}));
  CHECK(result.seq == 2);
  CHECK(result.epoch == m.db->stats().epoch);
  CHECK(result.durability == Durability::kDisk);
  CHECK(result.inserted == 2);
  CHECK(result.replaced == 0);
  const GetResult got = must(m.db->get("docs", {"b", "zz", "a"}, kAll));
  CHECK(got.missing == std::vector<std::string>{"zz"});
  REQUIRE(got.rows.size() == 2);
  CHECK(describe(got.rows[0]) == describe(numbered_row("b", 8)));
  CHECK(describe(got.rows[1]) == describe(row));
  CHECK(got.seq == 2);
}

TEST_CASE("put replaces the whole row, and the last of two equal ids wins") {
  DocsMachine m;
  m.put("a", 1);
  const WriteResult result = must(m.db->put("docs", {numbered_row("a", 2), numbered_row("b", 3), {"a", {}, {}, {{"n", value(4)}}}}));
  CHECK(result.inserted == 1);
  CHECK(result.replaced == 1);
  CHECK(m.number_of("a") == 4);
  const Row a = must(m.db->get("docs", {"a"}, kAll)).rows.at(0);
  CHECK(a.vectors.empty());
  CHECK(a.texts.empty());
  CHECK(m.db->stats().collections.at("docs").rows == 2);
}

TEST_CASE("set changes the named parts, reports missing rows and creates none") {
  DocsMachine m;
  m.put("a", 1);
  RowChange year{"a", {}, {}, {{"year", value(2026)}}};
  RowChange none{"zz", {}, {{"body", "text"}}, {}};
  const WriteResult result = must(m.db->set("docs", {year, none, none}));
  CHECK(result.seq == 3);
  CHECK(result.changed == 1);
  CHECK(result.inserted == 0);
  CHECK(result.replaced == 0);
  CHECK(result.missing == std::vector<std::string>{"zz"});
  Row expected = numbered_row("a", 1);
  expected.metadata["year"] = value(2026);
  CHECK(describe(must(m.db->get("docs", {"a"}, kAll)).rows.at(0)) == describe(expected));
  CHECK(m.db->stats().collections.at("docs").rows == 1);
}

TEST_CASE("the last of two changes of one row in one set wins, and the other has no effect") {
  DocsMachine m;
  m.put("a", 1);
  RowChange first{"a", {}, {}, {{"x", value(1)}, {"y", value(1)}}};
  RowChange second{"a", {}, {{"body", std::nullopt}}, {{"y", value(2)}}};
  CHECK(must(m.db->set("docs", {first, second})).changed == 1);
  Row expected = numbered_row("a", 1);
  expected.metadata["y"] = value(2);
  expected.texts.clear();
  CHECK(describe(must(m.db->get("docs", {"a"}, kAll)).rows.at(0)) == describe(expected));
}

TEST_CASE("remove counts the rows that existed, each once") {
  DocsMachine m;
  m.put("a", 1);
  m.put("b", 2);
  CHECK(must(m.db->remove("docs", {"a", "zz", "a"})).deleted == 1);
  CHECK(m.number_of("a") == -1);
  CHECK(m.number_of("b") == 2);
}

TEST_CASE("a write that changes nothing is not logged, and answers with the current seq") {
  DocsMachine m;
  m.put("a", 1);
  const uint64_t operations = m.fs.operations();
  CHECK(must(m.db->put("docs", {})).seq == 2);
  CHECK(must(m.db->set("docs", {})).seq == 2);
  const WriteResult set = must(m.db->set("docs", {{"zz", {}, {}, {{"n", value(1)}}}}));
  CHECK(set.seq == 2);
  CHECK(set.missing == std::vector<std::string>{"zz"});
  CHECK(must(m.db->remove("docs", {"zz"})).seq == 2);
  const WriteResult removed = must(m.db->remove_where("docs", equals("n", value(9))));
  CHECK(removed.seq == 2);
  CHECK(removed.deleted == 0);
  CHECK(removed.durability == Durability::kDisk);
  CHECK(m.fs.operations() == operations);
}

TEST_CASE("a `disk` write that changes nothing makes safe what it has seen") {
  for (uint64_t seed = 1; seed <= 10; ++seed) {
    DocsMachine m(seed);
    m.put("a", 1);
    m.remove("a", Durability::kOs);
    CHECK(must(m.db->remove("docs", {"a"}, Durability::kOs)).durability == Durability::kOs);
    const WriteResult again = must(m.db->remove("docs", {"a"}));  // "the row is gone, and it stays gone"
    CHECK(again.deleted == 0);
    CHECK(again.durability == Durability::kDisk);
    m.power_cut();
    REQUIRE_OK(m.open());
    CHECK(m.number_of("a") == -1);
  }
}

TEST_CASE("question 43: the sync for a `disk` write that changes nothing counts like every other one") {
  for (const bool fails : {false, true}) {
    CAPTURE(fails);
    DocsMachine m;
    m.put("a", 1, Durability::kOs);
    CHECK(m.db->stats().durable_seq == 1);
    if (fails) m.fs.fail_sync_at(m.fs.operations() + 1);
    const auto removed = m.db->remove("docs", {"zz"});
    if (fails) {
      CHECK_CODE(removed.status(), Code::kOutcomeUnknown);
      CHECK(m.db->stats().read_only);
      CHECK(m.db->stats().durable_seq == 1);
    } else {
      CHECK(must(removed).seq == 2);
      CHECK(removed->durability == Durability::kDisk);
      CHECK(m.db->stats().durable_seq == 2);
    }
  }
}

TEST_CASE("a purge age is reached although somebody sets the wall clock back") {
  struct TwoClocks : Clock {
    uint64_t wall_ms() override { return wall; }
    uint64_t steady_ms() override { return steady; }
    uint64_t wall = 1'800'000'000'000;
    uint64_t steady = 1000;
  } clock;
  SimFs fs(1);
  SimRandom random(1);
  Env env{fs, clock, random};
  const auto db = must(Database::open(env, "db", manual_options()));
  must(db->create_collection(docs_spec()));
  must(db->put("docs", {numbered_row("a", 1)}));
  must(db->remove("docs", {"a"}));
  clock.wall -= uint64_t{10} * 365 * 24 * 3600 * 1000;
  clock.steady += manual_options().purge_age_ms;
  must(db->put("docs", {numbered_row("b", 1)}));
  const std::vector<Step> steps = db->possible_steps();
  CHECK(std::ranges::find(steps, Step::kFlushBuild) != steps.end());
}

TEST_CASE("remove_where deletes what count_where counts, by declared fields only") {
  DocsMachine m;
  for (int i = 0; i < 6; ++i) must(m.db->put("docs", {numbered_row("r" + std::to_string(i), i % 2)}));
  CHECK(must(m.db->count_where("docs", equals("n", value(1)))) == 3);
  CHECK(must(m.db->remove_where("docs", equals("n", value(1)))).deleted == 3);
  CHECK(must(m.db->count_where("docs", equals("n", value(1)))) == 0);
  CHECK(m.db->stats().collections.at("docs").rows == 3);
  CHECK_CODE(m.db->remove_where("docs", equals("free", value(1))).status(), Code::kInvalidArgument);
  CHECK_CODE(m.db->count_where("docs", equals("free", value(1))).status(), Code::kInvalidArgument);
  CHECK_CODE(m.db->remove_where("docs", filter::Filter{}).status(), Code::kInvalidArgument);  // an empty `and`
}

TEST_CASE("a refused request changes nothing and never reaches the disk") {
  DocsMachine m;
  m.put("a", 1);
  const std::string before = contents(*m.db);
  const uint64_t operations = m.fs.operations();
  Database& db = *m.db;
  CHECK_CODE(db.put("none", {}).status(), Code::kNotFound);
  CHECK_CODE(db.put("docs", {numbered_row("b", 1), {"", {}, {}, {}}}).status(), Code::kInvalidArgument);
  CHECK_CODE(db.put("docs", {{"b", {{"v", {1, 2, 3}}}, {}, {}}}).status(), Code::kInvalidArgument);
  CHECK_CODE(db.put("docs", {{"b", {}, {}, {{"n", value("text")}}}}).status(), Code::kInvalidArgument);
  CHECK_CODE(db.put("docs", std::vector<Row>(kMaxRowsPerRequest + 1, Row{"b", {}, {}, {}})).status(), Code::kTooLarge);
  CHECK_CODE(db.set("none", {}).status(), Code::kNotFound);
  CHECK_CODE(db.set("docs", {{"a", {{"w", std::nullopt}}, {}, {}}}).status(), Code::kNotFound);
  CHECK_CODE(db.set("docs", {{"a", {}, {}, {{"n", value(1.5)}}}}).status(), Code::kInvalidArgument);
  CHECK_CODE(db.remove("none", {"a"}).status(), Code::kNotFound);
  CHECK_CODE(db.remove("docs", {"a", ""}).status(), Code::kInvalidArgument);
  CHECK_CODE(db.remove("docs", std::vector<std::string>(kMaxRowsPerRequest + 1, "a")).status(), Code::kTooLarge);
  CHECK_CODE(db.remove_where("none", equals("n", value(1))).status(), Code::kNotFound);
  CHECK_CODE(db.create_collection(docs_spec()).status(), Code::kAlreadyExists);
  CHECK_CODE(db.create_collection(docs_spec("a b")).status(), Code::kInvalidArgument);
  CHECK_CODE(db.drop_collection("none").status(), Code::kNotFound);
  CHECK_CODE(db.change_schema("none", {}).status(), Code::kNotFound);
  CHECK_CODE(db.change_schema("docs", {}).status(), Code::kInvalidArgument);
  CHECK(contents(db) == before);
  CHECK(db.stats().seq == 2);
  CHECK(m.fs.operations() == operations);
}

TEST_CASE("a schema changes while rows are stored, and old rows follow the rules of the new one") {
  DocsMachine m;
  m.put("a", 1);
  Row with_lang = numbered_row("b", 2);
  with_lang.metadata["lang"] = value(5);
  must(m.db->put("docs", {with_lang}));
  SchemaChange lang;
  lang.add_field = IndexedFieldSpec{"lang", filter::FieldType::kString};
  const Status refused = m.db->change_schema("docs", lang).status();
  CHECK_CODE(refused, Code::kInvalidArgument);
  CHECK(refused.message().find("b") != std::string::npos);
  m.remove("b");
  must(m.db->change_schema("docs", lang));
  CHECK_CODE(m.db->put("docs", {with_lang}).status(), Code::kInvalidArgument);

  SchemaChange add;
  add.add_vector = VectorFieldSpec{"w", 3, Metric::kL2, "m2"};
  must(m.db->change_schema("docs", add));
  SchemaChange to_w;
  to_w.default_vector = "w";
  CHECK_CODE(m.db->change_schema("docs", to_w).status(), Code::kInvalidArgument);  // row a has no w
  must(m.db->set("docs", {{"a", {{"w", std::vector<float>{1, 2, 3}}}, {}, {}}}));
  must(m.db->change_schema("docs", to_w));
  SchemaChange drop;
  drop.drop_vector = "v";
  must(m.db->change_schema("docs", drop));
  const Row a = must(m.db->get("docs", {"a"}, kAll)).rows.at(0);
  CHECK(a.vectors == std::map<std::string, std::vector<float>>{{"w", {1, 2, 3}}});
  // A2-4: a new field with the old name does not bring the dropped vectors back.
  add.add_vector = VectorFieldSpec{"v", 2, Metric::kDot, ""};
  must(m.db->change_schema("docs", add));
  CHECK(must(m.db->get("docs", {"a"}, kAll)).rows.at(0).vectors.size() == 1);
  CHECK(m.db->stats().collections.at("docs").rows_with_vector.at("v") == 0);
  REQUIRE_OK(m.open());
  CHECK(must(m.db->get("docs", {"a"}, kAll)).rows.at(0).vectors.size() == 1);
}

TEST_CASE("a collection that was dropped and created again is empty") {
  DocsMachine m;
  m.put("a", 1);
  must(m.db->drop_collection("docs"));
  CHECK_CODE(m.db->get("docs", {"a"}, kAll).status(), Code::kNotFound);
  must(m.db->create_collection(docs_spec()));
  CHECK(m.number_of("a") == -1);
  CHECK(m.db->stats().collections.at("docs").rows == 0);
  m.put("a", 5);
  REQUIRE_OK(m.open());
  CHECK(m.number_of("a") == 5);
}

TEST_CASE("a snapshot that a reader holds does not change") {
  DocsMachine m;
  m.put("a", 1);
  ListRequest all;
  const ListResult before = must(m.db->list("docs", all));
  m.put("b", 2);
  m.remove("a");
  CHECK(before.rows.size() == 1);
  CHECK(must(m.db->list("docs", all)).rows.at(0).id == "b");
}
