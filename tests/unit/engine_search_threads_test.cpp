// One thread plays a history and publishes snapshots. Others search old and new snapshots at the
// same time, and make segments from them as a worker does. The race detector watches.
#include <atomic>
#include <mutex>
#include <thread>

#include "engine_test_random.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint32_t kIds = 14;
constexpr uint32_t kSteps = 400;

struct Question {
  SearchRequest search;
  SearchResponse found;
  ListRequest list;
  ListResult listed;
};
using Answers = std::map<uint64_t, std::vector<Question>>;  // by seq

// Plays the history once without readers, and lets the reference answer some questions at each seq.
Answers reference_answers(uint64_t seed) {
  Chooser steps(seed);
  Chooser questions(seed + 1000);
  World world(test_schema());
  Answers out;
  for (uint32_t step = 0; step <= kSteps; ++step) {
    std::vector<Question>& now = out[world.seq()];
    while (now.size() < 3) {
      Question q;
      q.search = random_search(questions, world.schema());
      q.found = world.reference.search(world.schema(), world.seq(), q.search);
      q.list = random_list(questions, world.schema(), kIds);
      q.listed = world.reference.list(world.schema(), world.seq(), q.list);
      now.push_back(std::move(q));
    }
    random_step(steps, world, kIds);
  }
  return out;
}

// The first difference, or an empty text.
std::string check_snapshot(const Snapshot& snapshot, const Question& question, bool build) {
  SimClock clock;
  std::string problem = difference(must(search_rows(snapshot, "docs", question.search, clock)), question.found);
  if (problem.empty()) problem = difference(must(list_rows(snapshot, "docs", question.list)), question.listed);
  if (!problem.empty() || !build) return problem;
  const CollectionView& view = *snapshot.collections.at("docs");
  std::vector<Pick> picks;
  for (const auto& source : view.sources) {
    picks.push_back({source.get(), rows_in(source->visible_rows(snapshot.seq, source->row_count()))});
  }
  ThreadPool pool(0);
  const store::SegmentContent content = must(build_content(*view.schema, picks, kKey, pool));
  return content.ids.size() == view.totals.rows ? "" : "the new segment has another row count";
}

}  // namespace

TEST_CASE("threads search old and new snapshots while rows, marks, segments and fields change") {
  const uint64_t seed = seed_or(1);
  CAPTURE(seed);
  const Answers answers = reference_answers(seed);

  Chooser steps(seed);
  World world(test_schema());
  std::mutex mutex;  // protects snapshots and problem
  std::vector<std::shared_ptr<const Snapshot>> snapshots = {world.snapshot()};
  std::string problem;
  std::atomic<bool> done{false};
  std::atomic<uint64_t> checks{0};
  std::vector<std::thread> readers;
  for (uint64_t reader = 0; reader < 3; ++reader) {
    readers.emplace_back([&, reader] {
      Chooser choose(seed * 10 + reader);
      while (!done.load()) {
        std::shared_ptr<const Snapshot> snapshot;
        {
          const std::lock_guard lock(mutex);
          snapshot = choose.one_in(2) ? snapshots.back() : choose.of(snapshots);
        }
        const std::string found = check_snapshot(*snapshot, choose.of(answers.at(snapshot->seq)), choose.one_in(4));
        ++checks;
        if (found.empty()) continue;
        const std::lock_guard lock(mutex);
        problem = "seq " + std::to_string(snapshot->seq) + ": " + found;
        done = true;
      }
    });
  }
  for (uint32_t step = 0; step < kSteps && !done.load(); ++step) {
    while (checks.load() < step && !done.load()) std::this_thread::yield();  // so that all of them meet
    random_step(steps, world, kIds);
    const std::lock_guard lock(mutex);
    snapshots.push_back(world.snapshot());
    if (snapshots.size() > 30) snapshots.erase(snapshots.begin() + 5);  // the first five stay to the end
  }
  done = true;
  for (std::thread& reader : readers) reader.join();
  CHECK(problem == "");
  CHECK(checks.load() + 1 >= kSteps);
}
