// The committer's part of merges, graphs and purges. The rules are in merge.h and graph_job.h.
#include <algorithm>
#include <set>
#include <utility>

#include "base/plant.h"
#include "engine/catalog.h"
#include "engine/committer.h"
#include "engine/flush.h"
#include "engine/graph_job.h"
#include "engine/merge.h"

namespace vw {

// --- Merges and graphs ---

Rewrite Committer::rewrite_of(const Collection& collection, std::vector<LiveSegment> sources, bool must_go) const {
  return {collection.schema, state_.seq(), shared_.env.clock.wall_ms(), std::move(sources), must_go};
}

bool Committer::may_try(uint64_t segment) const {
  const auto failed = failed_.find(segment);
  return shared_.options.manual || failed == failed_.end() || shared_.env.clock.steady_ms() >= failed->second.again_ms;
}

std::optional<Job> Committer::next_job() {
  if (shared_.health.read_only()) return std::nullopt;
  // Without memory for the choice there is no job now. Jobs asks again later.
  auto job = no_throw([&]() -> Result<std::optional<Job>> { return choose_job(); });
  return job.ok() ? std::move(job).value() : std::nullopt;
}

std::optional<Job> Committer::choose_job() {
  const uint64_t now = shared_.env.clock.wall_ms();
  if (!VW_PLANT("engine.future_marks_never_age")) state_.bring_mark_times_back(now);
  std::erase_if(failed_, [&](const auto& failed) { return state_.find_segment(failed.first).first == nullptr; });
  if (has_purge()) {
    if (!purge_.has_value()) begin_purge();
    if (auto part = next_purge_part()) return part;
    // Nothing else runs until the purge is complete, except when all its parts wait after an error.
    if (purge_.has_value() && purge_->todo.empty()) return std::nullopt;
  }
  const auto may_use = [&](const LiveSegment& segment) { return may_try(segment.entry.number); };
  for (const MergeRule rule : {MergeRule::kMustGo, MergeRule::kLevel, MergeRule::kMarked}) {
    for (const auto& [number, collection] : state_.collections()) {
      if (collection.dropped_at != 0) continue;  // the next flush removes its files
      std::vector<LiveSegment> sources = choose_sources(collection, rule, shared_, now, may_use);
      if (!sources.empty()) return rewrite_of(collection, std::move(sources), rule == MergeRule::kMustGo);
    }
  }
  // A merge would throw a graph away, so graphs come last.
  for (const auto& [number, collection] : state_.collections()) {
    if (collection.dropped_at != 0) continue;
    if (auto graph = choose_graph(collection, shared_, first_new_file_, may_use)) return graph;
  }
  return std::nullopt;
}

Status Committer::publish_job(JobResult result) {
  VW_TRY(check_health());
  return std::visit([&](auto& part) {
    const Status published = no_throw([&] { return publish_part(part); });
    // Without the disk space of the new file, a flush has a better chance.
    if (!published.ok() && !shared_.health.read_only()) discard(shared_, part);
    if (!published.ok()) return published;
    part = {};  // it can be the last user of the sources, and then their files can go now
    return delete_files();
  }, result);
}

Status Committer::publish_part(RewriteResult& result) {
  const std::vector<LiveSegment>& sources = result.work.sources;
  const bool complete = std::ranges::all_of(sources, [&](const LiveSegment& s) { return state_.find_segment(s.entry.number).first != nullptr; });
  if (!complete && !VW_PLANT("engine.merge_of_gone_segments_published")) {
    VW_PROBE("engine.part_discarded");
    discard(shared_, result);
    return {};
  }
  State::copy_new_marks(result);
  store::Manifest next = manifest_;
  if (VW_PLANT("engine.merge_raises_flushed_seq")) next.flushed_seq = state_.seq();
  next.segments = state_.entries(manifest_.flushed_seq);
  std::erase_if(next.segments, [&](const store::SegmentEntry& entry) {
    return std::ranges::any_of(sources, [&](const LiveSegment& s) { return s.entry.number == entry.number; });
  });
  if (result.segment.has_value()) next.segments.push_back(State::entry_with_marks(*result.segment));
  VW_TRY(publish_manifest(std::move(next)));
  return stop_on(in_change([&] {
    for (const LiveSegment& source : sources) failed_.erase(source.entry.number);
    retire(state_.install(std::move(result)));
    publish_view();
    return Status();
  }));
}

Status Committer::publish_part(GraphResult& result) {
  const uint64_t segment = result.segment.entry.number;
  const auto [collection, at] = state_.find_segment(segment);
  // The object must be the same too. Another graph for it would be lost otherwise.
  const bool same = collection != nullptr && collection->segments[at].file == result.work.segment.file &&
                    find_vector(*collection->schema, result.work.field) != nullptr;
  if (!same && !VW_PLANT("engine.graph_of_gone_segment_published")) {
    VW_PROBE("engine.graph_discarded");
    discard(shared_, result);
    return {};
  }
  store::Manifest next = manifest_;
  next.segments = state_.entries(manifest_.flushed_seq);
  for (store::SegmentEntry& entry : next.segments) {
    if (entry.number == segment) entry.graphs[result.work.field] = result.number;
  }
  VW_TRY(publish_manifest(std::move(next)));
  return stop_on(in_change([&] {
    failed_.erase(segment);
    const auto old = result.work.segment.entry.graphs.find(result.work.field);
    if (old != result.work.segment.entry.graphs.end()) shared_.unused.add(store::file_name(store::FileKind::kGraph, old->second));
    state_.install(std::move(result));
    publish_view();
    return Status();
  }));
}

Status Committer::note_failed_job(const std::vector<uint64_t>& sources, const Status& error) {
  // A full disk and full memory can end at any time. Other errors mostly stay.
  const uint64_t longest = error.code() == Code::kResourceExhausted ? 60 * kRetryAfterMs : kLongestWaitMs;
  // Without memory for the note, the next try comes with the next look, after kLookAfterMs.
  static_cast<void>(no_throw([&] {
    for (const uint64_t source : sources) {
      Failed& failed = failed_[source];
      failed.wait_ms = std::min(std::max(2 * failed.wait_ms, kRetryAfterMs), longest);
      failed.again_ms = shared_.env.clock.steady_ms() + failed.wait_ms;
    }
    return Status();
  }));
  return delete_files();
}

void Committer::forget_failed_jobs() {
  failed_.clear();
  delete_again_ms_ = delete_wait_ms_ = 0;
}

// --- Purge ---

// After the flush, no memtable and no log holds a row that was deleted up to its seq. Only segments
// do, and exactly these are in the list. Later marks have a higher seq, and segments that come
// later never hold a row that was deleted before. So the list does not grow.
void Committer::begin_purge() {
  if (manifest_.flushed_seq < purge_target_ && !VW_PLANT("engine.purge_without_flush")) return;
  Purge purge;  // complete, or not there at all: a list that ends early would break the promise
  purge.seq = VW_PLANT("engine.purge_seq_is_the_newest") ? state_.seq() : manifest_.flushed_seq;
  for (const auto& [number, collection] : state_.collections()) {
    for (const LiveSegment& segment : collection.segments) {
      if (segment.file->marked_count() == 0 && !segment.file->has_dropped_field(*collection.schema)) continue;
      if (VW_PLANT("engine_memory.half_a_purge_begins")) purge_ = purge;
      purge.todo.push_back(segment.entry.number);
    }
  }
  purge_ = std::move(purge);
}

std::optional<Rewrite> Committer::next_purge_part() {
  if (!purge_.has_value()) return std::nullopt;
  if (VW_PLANT("engine.purge_forgets_a_segment") && !purge_->todo.empty()) purge_->todo.pop_back();
  // A flush can have removed it with its collection, and a merge can have replaced it.
  std::erase_if(purge_->todo, [&](uint64_t number) { return state_.find_segment(number).first == nullptr; });
  for (const uint64_t number : purge_->todo) {
    if (!may_try(number)) continue;
    const auto [collection, at] = state_.find_segment(number);
    return rewrite_of(*collection, {collection->segments[at]}, true);
  }
  return std::nullopt;
}

bool Committer::is_purge_part(const std::vector<uint64_t>& sources) const {
  if (!purge_.has_value()) return false;
  return std::ranges::any_of(sources, [&](uint64_t source) { return std::ranges::find(purge_->todo, source) != purge_->todo.end(); });
}

bool Committer::purge_can_go_on() const {
  if (shared_.health.read_only() || !purge_.has_value() || !purge_->todo.empty()) return false;
  if (!shared_.options.manual && shared_.env.clock.steady_ms() < purge_->again_ms) return false;
  if (!purge_->started) return true;
  return !shared_.unused.any_in_use(*shared_.held) || VW_PLANT("engine.purge_ignores_searches");
}

Status Committer::run_purge_step() {
  VW_TRY(check_health());
  // The publish is the last step that can fail in both. So the same step can run again.
  if (purge_->started) return no_throw([&] { return complete_purge(); });
  VW_TRY(no_throw([&] { return start_purge(); }));
  return delete_files();
}

Status Committer::start_purge() {
  store::Manifest next = manifest_;
  next.purge_started = purge_->seq;
  VW_TRY(publish_manifest(std::move(next)));
  purge_->started = true;
  return {};
}

Status Committer::complete_purge() {
  purge_->again_ms = shared_.env.clock.steady_ms() + kRetryAfterMs;
  if (!shared_.unused.empty()) VW_TRY(delete_files());
  if (!VW_PLANT("engine.purge_without_file_check") && !VW_PLANT("engine.purge_misses_a_failed_file")) VW_TRY(check_folder());
  store::Manifest next = manifest_;
  next.purge_completed = purge_->seq;
  VW_TRY(publish_manifest(std::move(next)));
  view_.purged_seq = manifest_.purge_completed;
  purge_.reset();
  return {};
}

// Every data file belongs to the manifest, or to a flush that runs now. That flush was sealed after
// the one of the purge, so its files hold no row that the purge promises to remove. No merge and no
// graph build runs during a purge step. So any other file is one that has to go.
Status Committer::check_folder() {
  VW_ASSIGN(const std::vector<std::string> names, shared_.env.fs.list(shared_.folder));
  std::set<std::string> listed;
  for (const store::SegmentEntry& entry : manifest_.segments) {
    listed.insert(store::file_name(store::FileKind::kSegment, entry.number));
    for (const auto& [field, number] : entry.graphs) listed.insert(store::file_name(store::FileKind::kGraph, number));
  }
  for (const LogPart& log : logs_) listed.insert(wal::log_name(log.number));
  for (const std::string& name : names) {
    const bool is_data = wal::log_number(name) != 0 || store::parse_name(name).number != 0;
    if (!is_data || listed.contains(name) || shared_.in_flush.contains(name)) continue;
    VW_PROBE("engine.purge_found_a_file");
    // Its name was lost if there was no memory for it. Then the next try deletes it.
    if (!shared_.unused.contains(name) && !VW_PLANT("engine_memory.lost_name_stays")) shared_.unused.add(name);
    return {Code::kResourceExhausted, "the purge waits, because the file " + name + " is still in the folder"};
  }
  return {};
}

}  // namespace vw
