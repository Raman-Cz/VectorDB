// A purge promises that no file in the folder holds a row that was deleted up to its seq.
#include <utility>

#include "engine_test_bench.h"
#include "engine_test_secret.h"

using namespace vw;
using namespace vw::test;

namespace {

// Every rewrite of a purge, without a Database.
void run_parts(Bench& bench) {
  while (bench.committer().next_job().has_value()) REQUIRE_OK(bench.committer().publish_job(bench.build_next_job()));
}

void put_rows(Bench& bench) {
  must(bench.commit(bench.put({secret_row(), numbered_row("a", 1), numbered_row("b", 1), numbered_row("c", 1), numbered_row("d", 1), numbered_row("e", 1)})));
  bench.flush();
}

}  // namespace

TEST_CASE("after a purge no file holds the row, whatever has removed it") {
  DocsMachine m;
  std::vector<Row> rows = {secret_row()};
  for (int i = 0; i < 20; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  SUBCASE("a delete") {
    must(m.db->put("docs", rows));
    must(m.db->flush());
    for (const auto& [what, needle] : secrets()) {
      CAPTURE(what);
      REQUIRE_FALSE(files_with(m.fs, needle).empty());  // the search itself works
    }
    m.remove("secretid");
  }
  SUBCASE("a delete in the memtable: only the log holds the row") {
    must(m.db->put("docs", rows));
    m.remove("secretid");
  }
  SUBCASE("a flush between the row and its mark") {
    must(m.db->put("docs", rows));
    must(m.db->flush());
    m.remove("secretid");
    must(m.db->flush());
    REQUIRE_OK(m.open());  // the mark has lost its seq
  }
  SUBCASE("a drop of the collection") {
    must(m.db->put("docs", rows));
    must(m.db->flush());
    must(m.db->drop_collection("docs"));
  }
  const uint64_t target = must(m.db->purge());
  CHECK(target == m.db->stats().seq);
  const std::string before = contents(*m.db);
  run_purge(m, target);
  CHECK(m.db->stats().purged_seq == target);
  CHECK(m.db->stats().job_error.empty());
  CHECK(contents(*m.db) == before);
  check_gone(m.fs);
  m.power_cut();
  check_gone(m.fs);
  REQUIRE_OK(m.open());
  CHECK(contents(*m.db) == before);
  CHECK(m.db->stats().purged_seq == target);  // the promise still holds
}

TEST_CASE("a purge removes the old version of a changed row, and the values of a dropped field") {
  DocsMachine m;
  SchemaChange add;
  add.add_vector = VectorFieldSpec{"w", 2, Metric::kL2, ""};
  must(m.db->change_schema("docs", add));
  Row row = secret_row("x");
  row.vectors["w"] = {0.777F, 0.888F};
  std::vector<Row> rows = {row};
  for (int i = 0; i < 20; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(m.db->put("docs", rows));
  must(m.db->flush());
  must(m.db->set("docs", {{"x", {{"v", std::vector<float>{1, 1}}}, {{"body", "new"}}, {{"free", std::nullopt}}}}));
  SchemaChange drop;
  drop.drop_vector = "w";
  must(m.db->change_schema("docs", drop));
  CHECK_FALSE(files_with(m.fs, bytes_of(std::vector<float>{0.777F, 0.888F})).empty());
  run_purge(m, must(m.db->purge()));
  check_gone(m.fs);
  CHECK(files_with(m.fs, bytes_of(std::vector<float>{0.777F, 0.888F})).empty());
}

TEST_CASE("a purge removes the values of a dropped field also if no row was deleted") {
  DocsMachine m;
  SchemaChange add;
  add.add_vector = VectorFieldSpec{"w", 2, Metric::kL2, ""};
  must(m.db->change_schema("docs", add));
  const std::vector<float> values = {0.777F, 0.888F};
  Row row = numbered_row("a", 1);
  row.vectors["w"] = values;
  must(m.db->put("docs", {row, numbered_row("b", 2)}));
  must(m.db->flush());
  SchemaChange drop;
  drop.drop_vector = "w";
  must(m.db->change_schema("docs", drop));
  REQUIRE_FALSE(files_with(m.fs, bytes_of(values)).empty());
  const uint64_t target = must(m.db->purge());
  // The purge begins after this flush. Before it, an ordinary rewrite could do the work.
  must(m.db->flush());
  REQUIRE_FALSE(files_with(m.fs, bytes_of(values)).empty());
  run_purge(m, target);
  CHECK(files_with(m.fs, bytes_of(values)).empty());
}

TEST_CASE("a purge ends although every step meets new deletes") {
  DocsMachine m;
  std::vector<Row> rows;
  for (int i = 0; i < 200; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  for (int part = 0; part < 4; ++part) {
    must(m.db->put("docs", {rows.begin() + part * 50, rows.begin() + (part + 1) * 50}));
    must(m.db->flush());
  }
  for (const int row : {0, 50, 100, 150}) m.remove("r" + std::to_string(row));
  const uint64_t target = must(m.db->purge());
  int next = 1;
  int steps = 0;
  run_purge(m, target, [&] {
    ++steps;
    for (int part = 0; part < 4; ++part) m.remove("r" + std::to_string(part * 50 + next));
    ++next;
  });
  CHECK(steps < 20);
  CHECK(m.db->stats().purged_seq >= target);
  CHECK(m.db->stats().purged_seq < m.db->stats().seq);  // it promises nothing about the later deletes
  CHECK(m.db->stats().collections.at("docs").deleted_rows > 0);
}

TEST_CASE("a purge without work, and two purges behind each other") {
  DocsMachine m;
  m.put("a", 1);
  const uint64_t first = must(m.db->purge());
  CHECK(m.db->stats().purged_seq < first);
  m.put("b", 1);
  const uint64_t second = must(m.db->purge());
  CHECK(second > first);
  run_purge(m, second);
  CHECK(m.db->stats().purged_seq == second);
  const uint64_t operations = m.fs.operations();
  CHECK(must(m.db->purge()) == second);
  CHECK(m.fs.operations() == operations);
  CHECK_FALSE(possible(*m.db, Step::kMergeBuild));
  CHECK_FALSE(possible(*m.db, Step::kMergePublish));
}

TEST_CASE("a purge that is asked during another one covers the later delete") {
  DocsMachine m;
  std::vector<Row> rows = {secret_row(), numbered_row("other", 5)};
  for (int i = 0; i < 20; ++i) rows.push_back(numbered_row("r" + std::to_string(i), i));
  must(m.db->put("docs", rows));
  must(m.db->flush());
  m.remove("other");
  const uint64_t first = must(m.db->purge());
  REQUIRE_OK(m.db->run_step(Step::kFlushBuild));
  REQUIRE_OK(m.db->run_step(Step::kFlushPublish));
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  m.remove("secretid");
  const uint64_t second = must(m.db->purge());
  run_purge(m, first);
  CHECK(m.db->stats().purged_seq < second);
  CHECK_FALSE(files_with(m.fs, secrets().at("text")).empty());
  run_purge(m, second);
  check_gone(m.fs);
}

TEST_CASE("a purge waits for a search with an old snapshot") {
  Bench bench;
  put_rows(bench);
  auto old = bench.view();
  must(bench.commit(bench.remove({"secretid"})));
  bench.flush();
  Committer& committer = bench.committer();
  committer.ask_purge(bench.view()->snapshot.seq);
  run_parts(bench);
  REQUIRE(committer.purge_can_go_on());
  REQUIRE_OK(committer.run_purge_step());  // started
  CHECK(must(get_rows(old->snapshot, "docs", {"secretid"}, kAll)).rows.size() == 1);  // so the file is still there
  CHECK_FALSE(committer.purge_can_go_on());
  CHECK(committer.view().purged_seq == 0);
  CHECK(committer.has_purge());
  old.reset();
  REQUIRE(committer.purge_can_go_on());
  REQUIRE_OK(committer.run_purge_step());
  check_gone(bench.fs);
  CHECK(committer.view().purged_seq == bench.view()->snapshot.seq);
  CHECK_FALSE(committer.has_purge());
}

TEST_CASE("a purge also waits for a search whose segment was replaced before the purge") {
  Bench bench;
  put_rows(bench);
  auto old = bench.view();
  must(bench.commit(bench.remove({"secretid", "a"})));
  REQUIRE_OK(bench.committer().publish_job(bench.build_next_job()));  // a normal rewrite
  bench.flush();
  bench.committer().ask_purge(bench.view()->snapshot.seq);
  run_parts(bench);
  REQUIRE_OK(bench.committer().run_purge_step());
  CHECK_FALSE(bench.committer().purge_can_go_on());
  old.reset();
  REQUIRE(bench.committer().purge_can_go_on());
  REQUIRE_OK(bench.committer().run_purge_step());
  check_gone(bench.fs);
}

TEST_CASE("a purge waits for files on hold") {
  Bench bench;
  put_rows(bench);
  auto hold = must(bench.committer().hold_files());
  must(bench.commit(bench.remove({"secretid"})));
  bench.flush();
  Committer& committer = bench.committer();
  committer.ask_purge(bench.view()->snapshot.seq);
  run_parts(bench);
  REQUIRE_OK(committer.run_purge_step());
  CHECK_FALSE(files_with(bench.fs, secrets().at("text")).empty());
  CHECK_FALSE(committer.purge_can_go_on());
  hold.reset();
  REQUIRE(committer.purge_can_go_on());
  REQUIRE_OK(committer.run_purge_step());
  check_gone(bench.fs);
  CHECK_FALSE(committer.has_purge());
}

TEST_CASE("a purge part is discarded when a flush drops its collection, and the purge still ends") {
  DocsMachine m;
  must(m.db->create_collection(docs_spec("other")));
  for (const char* name : {"docs", "other"}) must(m.db->put(name, {secret_row(), numbered_row("a", 1), numbered_row("b", 1)}));
  must(m.db->flush());
  m.remove("secretid");
  must(m.db->remove("other", {"secretid"}));
  const uint64_t target = must(m.db->purge());
  must(m.db->flush());
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));  // docs has the lower number, so it comes first
  must(m.db->drop_collection("docs"));
  must(m.db->flush());
  CHECK(m.files_like(".seg").size() == 3);  // the new file of the part, "other", and "docs", which the part has read
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  CHECK(m.files_like(".seg").size() == 1);
  run_purge(m, target);
  check_gone(m.fs);
  CHECK(m.db->stats().collections.at("other").rows == 2);
}

TEST_CASE("the files of a flush that runs now do not stop a purge") {
  Bench bench;
  put_rows(bench);
  must(bench.commit(bench.remove({"secretid"})));
  bench.flush();
  Committer& committer = bench.committer();
  committer.ask_purge(bench.view()->snapshot.seq);
  run_parts(bench);
  must(bench.commit(bench.put("new", 1)));
  bench.seal();
  FlushResult flush = must(build_flush(bench.shared, committer.oldest_sealed()));
  REQUIRE_OK(committer.run_purge_step());
  REQUIRE_OK(committer.run_purge_step());
  CHECK_FALSE(committer.has_purge());
  REQUIRE_OK(committer.publish_flush(flush));
  CHECK(bench.number_of("new") == 1);
}

TEST_CASE("a file that nobody owns stops the end of a purge until it is gone") {
  DocsMachine m;
  m.put("a", 1);
  const uint64_t target = must(m.db->purge());
  must(m.db->flush());
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  for (const char* name : {"db/00009999.seg", "db/00009998.graph", "db/00009997.wal"}) {
    must(m.fs.create(name));
    CHECK_CODE(m.db->run_step(Step::kMergePublish), Code::kResourceExhausted);
    CHECK(m.db->stats().job_error.find(name + 3) != std::string::npos);
    CHECK(m.db->stats().purged_seq < target);
    REQUIRE_OK(m.fs.remove(name));
  }
  must(m.fs.create("db/notes.txt"));  // not one of our names
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  CHECK(m.db->stats().purged_seq == target);
  CHECK(m.db->stats().job_error.empty());
}

TEST_CASE("a purge that a crash has stopped goes on after the open, if it had begun to delete") {
  DocsMachine m;
  must(m.db->put("docs", {secret_row(), numbered_row("a", 1)}));
  must(m.db->flush());
  m.remove("secretid");
  const uint64_t target = must(m.db->purge());
  must(m.db->flush());
  REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));
  REQUIRE_OK(m.db->run_step(Step::kMergePublish));  // started
  CHECK(m.db->stats().purged_seq < target);
  m.process_kill();
  REQUIRE_OK(m.open());
  CHECK(m.db->stats().purged_seq < target);
  run_purge(m, target);
  check_gone(m.fs);
}

TEST_CASE("a full disk, a refused delete or a failed read delays a purge, and it ends later") {
  DocsMachine m;
  must(m.db->put("docs", {secret_row(), numbered_row("a", 1), numbered_row("b", 1)}));
  must(m.db->flush());
  m.remove("secretid");
  const uint64_t target = must(m.db->purge());
  must(m.db->flush());
  SUBCASE("a full disk while the part is built") {
    m.fs.set_capacity(1);
    CHECK_CODE(m.db->run_step(Step::kMergeBuild), Code::kResourceExhausted);
    CHECK_FALSE(m.db->stats().job_error.empty());
  }
  SUBCASE("a full disk while the part is published") {
    REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
    m.fs.set_capacity(1);
    CHECK_CODE(m.db->run_step(Step::kMergePublish), Code::kResourceExhausted);
    CHECK(m.number_of("a") == 1);
  }
  SUBCASE("a failed read of a text") {
    m.fs.fail_read_at(m.fs.reads() + 1);
    CHECK_CODE(m.db->run_step(Step::kMergeBuild), Code::kIoError);
  }
  SUBCASE("a full disk at the end") {
    REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    m.fs.set_capacity(1);
    CHECK_CODE(m.db->run_step(Step::kMergePublish), Code::kResourceExhausted);
  }
  SUBCASE("a failed look into the folder") {
    REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    REQUIRE_OK(m.db->run_step(Step::kMergePublish));
    m.fs.fail_read_at(m.fs.reads() + 1);
    CHECK_CODE(m.db->run_step(Step::kMergePublish), Code::kIoError);
  }
  CHECK_FALSE(m.db->stats().read_only);
  CHECK(m.db->stats().purged_seq < target);
  m.fs.set_capacity(UINT64_MAX);
  run_purge(m, target);
  check_gone(m.fs);
  CHECK(m.db->stats().job_error.empty());
}

TEST_CASE("a file that a failed or discarded merge has left holds no purged row") {
  // The merge starts before the delete, so its file holds the row.
  const auto start = [](DocsMachine& m) {
    must(m.db->put("docs", {secret_row(), numbered_row("a", 1), numbered_row("b", 1)}));
    must(m.db->flush());
    m.remove("a");
  };
  SUBCASE("discarded") {
    DocsMachine m;
    start(m);
    REQUIRE_OK(m.db->run_step(Step::kMergeBuild));
    CHECK(files_with(m.fs, secrets().at("text")).size() == 2);  // the old segment and the new one
    must(m.db->drop_collection("docs"));
    must(m.db->flush());
    run_purge(m, must(m.db->purge()));
    check_gone(m.fs);
  }
  SUBCASE("a failed read of the new file") {
    int failed = 0;
    for (uint64_t n = 1; n < 100; ++n) {
      CAPTURE(n);
      DocsMachine m;
      start(m);
      m.fs.fail_read_at(m.fs.reads() + n);
      const Status built = m.db->run_step(Step::kMergeBuild);
      if (built.ok()) break;
      ++failed;
      m.remove("secretid");
      run_purge(m, must(m.db->purge()));
      check_gone(m.fs);
    }
    CHECK(failed > 5);
  }
}
