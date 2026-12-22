// What happens inside one group, and at the border between two. The tests talk to the committer
// itself, because only there several calls can wait at the same moment without threads.
#include <list>

#include "engine/recovery.h"
#include "engine_test_machine.h"

using namespace vw;
using namespace vw::test;

namespace {

class Bench {
 public:
  explicit Bench(const Options& options = manual_options()) : shared(env, "db", options), opened(must(open_folder(shared))) {
    must(commit(CreateCall{docs_spec()}));
  }

  Committer& committer() { return *opened.committer; }
  std::shared_ptr<const Published> view() { return committer().view().get(); }
  std::shared_ptr<const store::Schema> schema(const std::string& name = "docs") { return view()->snapshot.collections.at(name)->schema; }

  // --- Calls that are ready to wait. ---
  Call put(const std::vector<Row>& rows) { return must(make_put(*schema(), rows)); }
  Call put(const std::string& id, int n) { return put({numbered_row(id, n)}); }
  Call set(const std::string& id, const std::string& key, int n) {
    return must(make_set(*schema(), {RowChange{id, {}, {}, {{key, value(n)}}}}));
  }
  Call remove(std::vector<std::string> ids) { return must(make_remove("docs", std::move(ids))); }

  // Puts a call at the end of the queue. Its answer comes with a later commit().
  std::future<Result<WriteResult>> wait(Call call, Durability level = Durability::kDisk) {
    Waiting& waiting = calls_.emplace_back(std::move(call), level);
    queue_.push_back(&waiting);
    return waiting.answer.get_future();
  }
  // Commits everything that waits. Returns the number of groups.
  int commit_all() {
    int groups = 0;
    for (; !queue_.empty(); ++groups) committer().commit(queue_);
    return groups;
  }
  Result<WriteResult> commit(Call call, Durability level = Durability::kDisk) {
    auto answer = wait(std::move(call), level);
    commit_all();
    return answer.get();
  }
  int number_of(const std::string& id) {
    const GetResult got = must(get_rows(view()->snapshot, "docs", {id}, kAll));
    return got.rows.empty() ? -1 : static_cast<int>(std::get<int64_t>(got.rows[0].metadata.at("n").data));
  }
  uint64_t syncs() const {
    uint64_t count = 0;
    for (const std::string& line : fs.trace()) count += line.find(" sync ") != std::string::npos ? 1 : 0;
    return count;
  }

  SimFs fs{1};
  SimClock clock;
  SimRandom random{1};
  Env env{fs, clock, random};
  Shared shared;
  Opened opened;

 private:
  std::list<Waiting> calls_;
  std::deque<Waiting*> queue_;
};

}  // namespace

TEST_CASE("requests that wait together share one group and one sync, in their order") {
  Bench b;
  const uint64_t syncs = b.syncs();
  auto first = b.wait(b.put("a", 1));
  auto second = b.wait(b.put("a", 2));
  auto third = b.wait(b.remove({"a", "zz"}));
  auto fourth = b.wait(b.put("a", 4));
  auto fifth = b.wait(b.remove({"b"}));
  CHECK(b.commit_all() == 1);
  CHECK(b.syncs() == syncs + 1);
  CHECK(must(first.get()).inserted == 1);
  CHECK(must(second.get()).replaced == 1);
  CHECK(must(third.get()).deleted == 1);
  const WriteResult last = must(fourth.get());
  CHECK(last.inserted == 1);
  CHECK(last.seq == 5);
  CHECK(must(fifth.get()).deleted == 0);
  CHECK(b.number_of("a") == 4);
}

TEST_CASE("an `os` request in a group that is synced has reached the level `disk`") {
  Bench b;
  auto os = b.wait(b.put("a", 1), Durability::kOs);
  auto disk = b.wait(b.put("b", 2));
  CHECK(b.commit_all() == 1);
  CHECK(must(os.get()).durability == Durability::kDisk);
  CHECK(must(disk.get()).durability == Durability::kDisk);
  const uint64_t syncs = b.syncs();
  CHECK(must(b.commit(b.put("c", 3), Durability::kOs)).durability == Durability::kOs);
  CHECK(b.syncs() == syncs);
}

TEST_CASE("a refused request leaves the others of its group alone") {
  Bench b;
  auto first = b.wait(b.put("a", 1));
  auto unknown = b.wait(must(make_remove("none", {"a"})));
  auto third = b.wait(b.put("b", 3));
  CHECK(b.commit_all() == 1);
  CHECK(must(first.get()).seq == 2);
  CHECK_CODE(unknown.get().status(), Code::kNotFound);
  CHECK(must(third.get()).seq == 3);  // a refused request uses no seq
}

TEST_CASE("a set sees every earlier request, also one that waits in the same queue") {
  Bench b;
  must(b.commit(b.put("a", 1)));
  auto put = b.wait(b.put("a", 2));
  auto other = b.wait(b.set("b", "x", 1));  // b does not exist, and nobody touches it: the same group
  auto set = b.wait(b.set("a", "x", 1));    // it reads what the put has written: a new group
  CHECK(b.commit_all() == 2);
  REQUIRE_OK(put.get().status());
  CHECK(must(other.get()).missing == std::vector<std::string>{"b"});
  CHECK(must(set.get()).changed == 1);
  CHECK(b.number_of("a") == 2);
}

TEST_CASE("a set after a remove of the same row finds nothing") {
  Bench b;
  must(b.commit(b.put("a", 1)));
  auto removed = b.wait(b.remove({"a"}));
  auto set = b.wait(b.set("a", "x", 1));
  b.commit_all();
  CHECK(must(removed.get()).deleted == 1);
  CHECK(must(set.get()).missing == std::vector<std::string>{"a"});
  CHECK(b.number_of("a") == -1);
}

TEST_CASE("a delete by filter sees the rows of every earlier request") {
  Bench b;
  must(b.commit(b.put("a", 1)));
  auto put = b.wait(b.put("b", 1));
  auto away = b.wait(b.put("a", 2));
  auto removed = b.wait(RemoveWhereCall{"docs", equals("n", value(1))});
  auto after = b.wait(b.put("c", 1));
  CHECK(b.commit_all() == 2);
  CHECK(must(removed.get()).deleted == 1);
  CHECK(b.number_of("a") == 2);
  CHECK(b.number_of("b") == -1);
  CHECK(b.number_of("c") == 1);
}

TEST_CASE("A8: a put that was checked before its collection was dropped is refused") {
  Bench b;
  auto drop = b.wait(DropCall{"docs"});
  auto put = b.wait(b.put("a", 1));
  auto removed = b.wait(b.remove({"a"}));
  auto set = b.wait(b.set("a", "n", 1));
  b.commit_all();
  REQUIRE_OK(drop.get().status());
  CHECK_CODE(put.get().status(), Code::kNotFound);
  CHECK_CODE(removed.get().status(), Code::kNotFound);
  CHECK_CODE(set.get().status(), Code::kNotFound);
}

TEST_CASE("A8: a put for a dropped collection does not go into a new one with the same name") {
  Bench b;
  must(b.commit(b.put("a", 1)));
  auto old_put = b.wait(b.put("a", 2));  // it is prepared now, but it waits behind the next two
  auto old_set = b.wait(b.set("a", "n", 3));
  Bench other;  // only to show that the order in the queue is what matters
  auto drop = other.wait(DropCall{"docs"});
  CollectionSpec wide = docs_spec();
  wide.vectors[0].dim = 5;
  auto create = other.wait(CreateCall{wide});
  auto put = other.wait(other.put("a", 1));
  auto set = other.wait(other.set("a", "n", 1));
  other.commit_all();
  REQUIRE_OK(create.get().status());
  CHECK_CODE(put.get().status(), Code::kNotFound);
  CHECK_CODE(set.get().status(), Code::kNotFound);
  CHECK(other.number_of("a") == -1);
  b.commit_all();
  REQUIRE_OK(old_put.get().status());
  REQUIRE_OK(old_set.get().status());
}

TEST_CASE("A8: a put is checked against a field that was added or dropped while it waited") {
  Bench b;
  SchemaChange lang;
  lang.add_field = IndexedFieldSpec{"lang", filter::FieldType::kString};
  Row wrong = numbered_row("a", 1);
  wrong.metadata["lang"] = value(5);
  auto change = b.wait(ChangeCall{"docs", lang});
  auto refused = b.wait(b.put({wrong}));
  auto also_refused = b.wait(b.set("b", "lang", 5));
  auto good = b.wait(b.put("b", 2));
  auto now_refused = b.wait(b.set("b", "lang", 5));
  b.commit_all();
  REQUIRE_OK(change.get().status());
  CHECK_CODE(refused.get().status(), Code::kInvalidArgument);
  CHECK(must(also_refused.get()).missing.size() == 1);  // the row did not exist, so nothing was wrong
  REQUIRE_OK(good.get().status());
  CHECK_CODE(now_refused.get().status(), Code::kInvalidArgument);

  SchemaChange add;
  add.add_vector = VectorFieldSpec{"w", 1, Metric::kDot, ""};
  must(b.commit(ChangeCall{"docs", add}));
  SchemaChange drop;
  drop.drop_vector = "w";
  auto dropped = b.wait(ChangeCall{"docs", drop});
  auto with_w = b.wait(b.put({{"c", {{"w", {1}}}, {}, {}}}));
  auto set_w = b.wait(must(make_set(*b.schema(), {{"b", {{"w", std::vector<float>{1}}}, {}, {}}})));
  b.commit_all();
  REQUIRE_OK(dropped.get().status());
  CHECK_CODE(with_w.get().status(), Code::kNotFound);
  CHECK_CODE(set_w.get().status(), Code::kNotFound);
}

TEST_CASE("a new field is compared with rows that waited in front of it") {
  Bench b;
  Row row = numbered_row("a", 1);
  row.metadata["lang"] = value(5);
  SchemaChange lang;
  lang.add_field = IndexedFieldSpec{"lang", filter::FieldType::kString};
  auto put = b.wait(b.put({row}));
  auto change = b.wait(ChangeCall{"docs", lang});
  b.commit_all();
  REQUIRE_OK(put.get().status());
  CHECK_CODE(change.get().status(), Code::kInvalidArgument);
}

TEST_CASE("a group ends at 16 MiB, and a larger request is a group of its own") {
  Bench b;
  const auto large = [&](const std::string& id, uint64_t mib) {
    std::vector<Row> rows;
    for (uint64_t i = 0; i < mib; ++i) rows.push_back({id + std::to_string(i), {}, {{"body", std::string(1 << 20, '.')}}, {}});
    return b.put(rows);
  };
  auto one = b.wait(large("a", 7));
  auto two = b.wait(large("b", 7));
  auto three = b.wait(large("c", 7));
  auto four = b.wait(large("d", 20));
  auto five = b.wait(b.put("e", 1));
  CHECK(b.commit_all() == 4);  // a and b, c, d, e
  for (auto* answer : {&one, &two, &three, &four, &five}) REQUIRE_OK(answer->get().status());
}

TEST_CASE("A11: a request whose result is above 64 MiB is refused before the log") {
  Options options = manual_options();
  options.flush_bytes = uint64_t{1} << 40;
  Bench b(options);
  std::vector<Row> rows;
  for (int i = 0; i < 70; ++i) rows.push_back({"r" + std::to_string(i), {}, {{"body", std::string(1 << 20, '.')}}, {}});
  CHECK_CODE(make_put(*b.schema(), rows).status(), Code::kTooLarge);
  for (Row& row : rows) must(b.commit(b.put({row})));
  std::vector<RowChange> changes;
  for (const Row& row : rows) changes.push_back({row.id, {}, {}, {{"n", value(1)}}});
  const std::string before = b.fs.trace().back();
  CHECK_CODE(b.commit(must(make_set(*b.schema(), changes))).status(), Code::kTooLarge);  // small call, large rows
  CHECK(b.fs.trace().back() == before);
  CHECK(must(b.commit(b.set("r1", "n", 2))).changed == 1);
}

TEST_CASE("A11: a delete by filter with more than 64 MiB of ids is refused before the log") {
  Options options = manual_options();
  options.flush_bytes = options.log_flush_bytes = uint64_t{1} << 40;
  Bench b(options);
  const std::string long_end(500, 'x');
  constexpr int kPuts = 14;
  for (int p = 0; p < kPuts; ++p) {
    std::vector<Row> rows;
    for (uint32_t i = 0; i < kMaxRowsPerRequest; ++i) {
      rows.push_back({std::to_string(p) + "/" + std::to_string(i) + long_end, {}, {}, {{"n", value(p < 13 ? 1 : 2)}}});
    }
    must(b.commit(b.put(rows), Durability::kOs));
  }
  filter::Filter any;
  any.op = filter::Op::kExists;
  any.field = "n";
  const uint64_t seq = b.view()->snapshot.seq;
  CHECK_CODE(b.commit(RemoveWhereCall{"docs", any}).status(), Code::kTooLarge);
  CHECK(b.view()->snapshot.seq == seq);
  CHECK(must(b.commit(RemoveWhereCall{"docs", equals("n", value(2))})).deleted == kMaxRowsPerRequest);
}
