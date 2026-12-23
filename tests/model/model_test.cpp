// Random requests, crashes and faults against vw::Database. test_model links the engine, and
// test_model_toy links the toy engine, which has a planted mistake for each rule of the checker.
// Each case runs for a fixed number of seconds, and at least a fixed number of seeds.
#include <algorithm>
#include <chrono>
#include <cstdlib>

#include "base/plant.h"
#include "engine/database.h"
#include "model/checker.h"
#include "model/rules.h"
#include "model/watch_fs.h"
#include "test_util.h"

using namespace vw;
using namespace vw::model;

namespace {

#if defined(VW_MODEL_TOY)
constexpr bool kToy = true;
#else
constexpr bool kToy = false;
#endif

Counters all_counters;
bool one_run_failed = false;  // the first failure is enough; the others often have the same cause

class Budget {
 public:
  explicit Budget(double seconds) : seconds_(seconds) {}
  bool left() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count() < seconds_;
  }

 private:
  std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
  double seconds_;
};

RunResult check_run(const RunConfig& config) {
  runner_path = VW_RUNNER;
  RunResult result = run(config);
  all_counters.add_all(result.counters);
  if (!result.ok) {
    one_run_failed = true;
    FAIL_CHECK(explain(config, result, 8));
  }
  return result;
}

void check_seeds(Shape shape, uint64_t at_least, double seconds, bool threads = false) {
  const Budget budget(seconds);
  const uint64_t first = vw::test::seed_or(1);
  uint64_t runs = 0;
  for (; !one_run_failed && (runs < at_least || budget.left()); ++runs) {
    check_run({.seed = first + runs, .shape = shape, .threads = threads});
  }
  MESSAGE(runs << " runs from seed " << first);
}

Workload fixed(std::vector<Op> ops) {
  Workload work;
  work.options.min_free_disk = work.options.min_free_for_deletes = 4096;
  work.options.workers = 0;
  work.ops = std::move(ops);
  return work;
}

Op create_docs() {
  Op op{.kind = OpKind::kCreate};
  op.spec = {"docs", {{"v", 2, index::Metric::kDot, "m"}}, "", {"body"}, {{"year", filter::FieldType::kInt}}};
  return op;
}

Op put_docs(std::vector<Row> rows) {
  Op op{.kind = OpKind::kPut, .collection = "docs"};
  op.rows = std::move(rows);
  return op;
}

filter::Value nested(int depth) {
  filter::Value value{int64_t{1}};
  for (int i = 0; i < depth; ++i) value = {filter::List{value}};
  return value;
}

}  // namespace

TEST_CASE("without faults, every answer equals the model") { check_seeds(Shape::kPlain, 20, 10); }

TEST_CASE("after a crash at every disk operation, the state is that of the first k requests") {
  const Budget budget(10);
  const uint64_t first = vw::test::seed_or(1);
  uint64_t runs = 0;
  for (uint64_t seed = first; !one_run_failed && (seed < first + 2 || budget.left()); ++seed) {
    for (const Fault crash : {Fault::kPowerCut, Fault::kKill}) {
      for (uint64_t at = 1; !one_run_failed; ++at, ++runs) {
        if (!check_run({.seed = seed, .shape = Shape::kShort, .crash_at = at, .crash = crash}).crashed) break;
      }
    }
  }
  MESSAGE(runs << " crashes");
}

TEST_CASE("after a second crash at every operation of the reopen, nothing more is lost") {
  const Budget budget(6);
  const uint64_t seed = vw::test::seed_or(3);
  uint64_t runs = 0;
  for (uint64_t at = 1; !one_run_failed && budget.left(); at += 2) {
    bool crashed = false;
    for (uint64_t again = 1; !one_run_failed; ++again, ++runs) {
      const RunResult result = check_run({.seed = seed, .shape = Shape::kShort, .crash_at = at, .crash_again_at = again});
      crashed = result.crashed;
      if (result.counters.of("crash during an open") == 0 || again > 200) break;
    }
    if (!crashed) break;
  }
  MESSAGE(runs << " pairs of crashes");
}

TEST_CASE("crashes, failed writes, failed syncs, full disks and unreadable files never give a wrong answer") {
  check_seeds(Shape::kMixed, 60, 12);
}

TEST_CASE("damaged bytes give a refusal or a right answer") { check_seeds(Shape::kDamage, 60, 5); }

TEST_CASE("the same promises hold with the engine's own threads") {
  check_seeds(Shape::kPlain, 3, 2, true);
  check_seeds(Shape::kMixed, 5, 2, true);
}

TEST_CASE("the same seed gives the same disk operations and the same answers") {
  for (const Shape shape : {Shape::kPlain, Shape::kMixed, Shape::kDamage}) {
    for (uint64_t seed = 1; seed <= 6 && !one_run_failed; ++seed) {
      const std::string difference = difference_between_runs({.seed = seed, .shape = shape});
      one_run_failed = one_run_failed || !difference.empty();
      CHECK_MESSAGE(difference.empty(), difference);
    }
  }
}

TEST_CASE("the limits of docs/API.md section 8 hold") {
  std::vector<Op> ops = {create_docs(), put_docs({{"a", {{"v", {1, 2}}}, {{"body", "one"}}, {}}})};
  std::vector<Row> many(10'000);
  for (size_t i = 0; i < many.size(); ++i) many[i].id = "n" + std::to_string(i);
  ops.push_back(put_docs(many));
  many.push_back({"one more", {}, {}, {}});
  ops.push_back(put_docs(many));
  ops.push_back(put_docs({{std::string(512, 'i'), {}, {}, {}}}));
  ops.push_back(put_docs({{std::string(513, 'i'), {}, {}, {}}}));
  ops.push_back(put_docs({{"m", {}, {}, {{"large", {std::string(900'000, 'm')}}}}}));
  ops.push_back(put_docs({{"m", {}, {}, {{"large", {std::string(1'100'000, 'm')}}}}}));
  ops.push_back(put_docs({{"t", {}, {{"body", std::string(4'000'000, ' ') + "end"}}, {}}}));
  ops.push_back(put_docs({{"t", {}, {{"body", std::string(4'300'000, ' ') + "end"}}, {}}}));
  ops.push_back(put_docs({{"deep", {}, {}, {{"x", nested(12)}}}}));
  ops.push_back(put_docs({{"deep", {}, {}, {{"x", nested(20)}}}}));
  Op wide{.kind = OpKind::kCreate};
  wide.spec.name = "wide";
  wide.spec.default_vector = "f0";
  for (int i = 0; i < 16; ++i) wide.spec.vectors.push_back({"f" + std::to_string(i), 2, index::Metric::kL2, ""});
  ops.push_back(wide);
  wide.spec.name = "wider";
  wide.spec.vectors.push_back({"f16", 2, index::Metric::kL2, ""});
  ops.push_back(wide);
  wide.spec.vectors = {{"f0", 8192, index::Metric::kL2, ""}};
  ops.push_back(wide);
  wide.spec.name = "widest";
  wide.spec.vectors[0].dim = 8193;
  ops.push_back(wide);
  Op count{.kind = OpKind::kCountWhere, .collection = "docs"};
  count.filter = filter::Filter{filter::Op::kIn, "year", std::vector<filter::Value>(10'000, {int64_t{1}}), {}};
  ops.push_back(count);
  count.filter->values.push_back({int64_t{2}});
  ops.push_back(count);
  const filter::Filter part{filter::Op::kExists, "year", {}, {}};
  count.filter = filter::Filter{filter::Op::kOr, "", {}, std::vector<filter::Filter>(1023, part)};
  ops.push_back(count);
  count.filter->children.push_back(part);
  ops.push_back(count);
  Op list{.kind = OpKind::kList, .collection = "docs"};
  for (const uint32_t limit : {10'000U, 10'001U}) {
    list.list.limit = limit;
    ops.push_back(list);
  }
  Op get{.kind = OpKind::kGet, .collection = "docs"};
  for (const size_t ids : {size_t{0}, size_t{10'000}, size_t{10'001}}) {
    get.ids.assign(ids, "n1");
    ops.push_back(get);
  }
  RunConfig config{.shape = Shape::kShort};  // the state is compared once, at the end
  const RunResult result = run(config, fixed(ops));
  CHECK_MESSAGE(result.ok, result.report);
}

TEST_CASE("a folder has one owner") {
  SimFs disk(1);
  WatchFs fs(disk);
  TestClock clock;
  SimRandom random(1);
  Env env{fs, clock, random};
  Options options;
  options.workers = 0;
  options.manual = true;
  {
    auto first = vw::test::must(Database::open(env, "db", options));
    auto second = vw::test::must(Database::open(env, "db", options));
    CHECK(first.get() == second.get());
  }
  const auto other_process = vw::test::must(disk.lock("db", "somebody else"));
  const size_t before = fs.event_count();
  CHECK_CODE(Database::open(env, "db", options).status(), Code::kLocked);
  CHECK(fs.event_count() == before);
}

TEST_CASE("the random runs reach every interesting situation") {
  if (one_run_failed) return;
  std::string holes;
  for (const std::string& name : expected_situations()) {
    // The toy engine has no graph, its backup is one file that is complete or not there, and it reads
    // a row completely or not at all.
    if (kToy && (name == "graph search" || name == "backup cut off, copy refused" || name == "salvaged a part of a row")) continue;
    if (all_counters.of(name) == 0) holes += name + "; ";
  }
  if (kToy) {
    CHECK_MESSAGE(holes.empty(), "never happened: " << holes);
  } else {
    WARN_MESSAGE(holes.empty(), "HOLES IN THIS TEST, never happened: " << holes);
  }
}

#if defined(VW_MODEL_TOY) && defined(VW_TEST_HOOKS)  // without planted bugs, no workload fails
TEST_CASE("a failing workload is made short, and the printed command repeats it") {
  if (one_run_failed) return;
  hooks::set_plant("model.no_sync");
  RunConfig failing{.shape = Shape::kMixed};
  while (run(failing).ok) ++failing.seed;
  const Shrunk shrunk = shrink(failing, 20);
  CHECK_FALSE(shrunk.result.ok);
  CHECK(shrunk.config.keep.size() <= 6);
  CHECK_FALSE(run(shrunk.config).ok);
  CHECK(command_of(shrunk.config).find("--keep ") != std::string::npos);
  const std::string text = explain(failing, run(failing), 10);
  CHECK(text.starts_with("BROKEN PROMISE: "));
  CHECK(std::count(text.begin(), text.end(), '\n') <= 60);
  CHECK(is_utf8(text));
  hooks::set_plant("");
  CHECK(run(shrunk.config).ok);
}
#endif
