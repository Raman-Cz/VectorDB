// The committer without a Database around it. Only here can several calls wait at the same moment
// without threads.
#pragma once

#include <algorithm>
#include <atomic>
#include <deque>
#include <future>
#include <list>

#include "engine/flush.h"
#include "engine/graph_job.h"
#include "engine/merge.h"
#include "engine/recovery.h"
#include "engine_test_counting_fs.h"
#include "engine_test_machine.h"

namespace vw::test {

class Bench {
 public:
  explicit Bench(const Options& options = manual_options(), uint64_t seed = 1)
      : fs(seed), shared(env, "db", options), opened(must(open_folder(shared))) {
    must(commit(CreateCall{docs_spec()}));
  }

  Committer& committer() { return *opened.committer; }
  std::shared_ptr<const Published> view() { return committer().view().get(); }
  std::shared_ptr<const store::Schema> schema(const std::string& name = "docs") { return view()->snapshot.collections.at(name)->schema; }

  // --- Calls that are ready to wait. ---
  Call put(const std::vector<Row>& rows) {
    RequestMemory memory(shared);
    return must(make_put(*schema(), rows, memory));
  }
  Call set(const std::vector<RowChange>& changes) {
    RequestMemory memory(shared);
    return must(make_set(*schema(), changes, memory));
  }
  Call put(const std::string& id, int n) { return put({numbered_row(id, n)}); }
  Call set(const std::string& id, const std::string& key, int n) {
    return set({RowChange{id, {}, {}, {{key, value(n)}}}});
  }
  Call remove(std::vector<std::string> ids) { return must(make_remove("docs", std::move(ids))); }

  // Puts a call at the end of the queue. Its answer comes with a later commit().
  std::future<Result<WriteResult>> wait(Call call, Durability level = Durability::kDisk) {
    Waiting& waiting = calls_.emplace_back(std::move(call), level);
    queue_.push_back(&waiting);
    return waiting.answer.get_future();
  }
  // Commits one group. Returns the number of calls that still wait.
  size_t commit_once() {
    committer().commit(queue_);
    return queue_.size();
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
  // --- One step of the background work each. ---
  void seal() { REQUIRE_OK(committer().seal_memtable()); }
  void flush() {
    if (committer().oldest_sealed() == nullptr) seal();
    FlushResult built = must(build_flush(shared, committer().oldest_sealed()));
    REQUIRE_OK(committer().publish_flush(built));
  }
  Rewrite next_rewrite() {
    auto work = committer().next_job();
    REQUIRE(work.has_value());
    REQUIRE(std::holds_alternative<Rewrite>(*work));
    return std::get<Rewrite>(*std::move(work));
  }
  RewriteResult build_next_job() { return must(build_rewrite(shared, next_rewrite())); }
  GraphResult build_next_graph() {
    auto work = committer().next_job();
    REQUIRE(work.has_value());
    REQUIRE(std::holds_alternative<GraphBuild>(*work));
    return must(build_graph(shared, std::get<GraphBuild>(*std::move(work)), std::atomic<bool>(false)));
  }
  bool in_folder(uint64_t segment) {
    const std::vector<std::string> names = must(fs.list("db"));
    return std::ranges::find(names, store::file_name(store::FileKind::kSegment, segment)) != names.end();
  }
  // The file numbers of the segments, as the manifest names them.
  std::vector<uint64_t> segments() {
    std::vector<uint64_t> out;
    for (const auto& entry : must(store::read_manifest(fs, "db")).segments) out.push_back(entry.number);
    return out;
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

  SimFs fs;
  CountingFs watched{fs};  // the engine uses this one
  SimClock clock;
  SimRandom random{1};
  Env env{watched, clock, random};
  Shared shared;
  Opened opened;

 private:
  std::list<Waiting> calls_;
  std::deque<Waiting*> queue_;
};

}  // namespace vw::test
