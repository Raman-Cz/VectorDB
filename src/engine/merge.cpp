#include "engine/merge.h"

#include <algorithm>
#include <map>
#include <utility>

#include "base/plant.h"
#include "engine/flush.h"
#include "engine/picked_content.h"

namespace vw {

uint32_t level_of(uint64_t bytes) {
  uint32_t level = 0;
  for (uint64_t units = bytes >> 25; units >= 8; units /= 8) ++level;  // 32 MiB
  return level;
}

uint64_t live_bytes(const LiveSegment& segment) {
  const uint32_t rows = std::max<uint32_t>(segment.entry.row_count, 1);
  const uint32_t marked = segment.file->marked_count();
  return marked == rows ? 0 : segment.entry.bytes - segment.entry.bytes / rows * marked;
}

uint64_t live_bytes(const Rewrite& work) {
  uint64_t bytes = 0;
  for (const LiveSegment& source : work.sources) bytes += live_bytes(source);
  return bytes;
}

namespace {

bool must_go(const LiveSegment& segment, const store::Schema& schema, uint64_t age_ms, uint64_t now_ms) {
  const uint64_t oldest = segment.entry.oldest_mark_ms;
  if (oldest != 0 && now_ms >= oldest && now_ms - oldest >= age_ms && !VW_PLANT("engine.old_marks_stay")) return true;
  return segment.file->has_dropped_field(schema) && !VW_PLANT("engine.dropped_field_stays");
}

bool many_marks(const LiveSegment& segment) {
  const uint64_t marked = segment.file->marked_count();
  return marked > 0 && marked * (VW_PLANT("engine.rewrites_too_late") ? 4 : 5) >= segment.entry.row_count;
}

// If one segment can hold all these rows, and if the merge can start.
bool fit_together(const std::vector<LiveSegment>& segments, const store::Schema& schema, const Shared& shared) {
  uint64_t bytes = 0;
  uint64_t memory = 0;
  uint64_t rows = 0;
  for (const LiveSegment& segment : segments) {
    const uint64_t live = segment.entry.row_count - segment.file->marked_count();
    bytes += live_bytes(segment);
    memory += build_memory(*segment.file, live, schema);
    rows += live;
  }
  // The memory can be more than the bytes in the file. Writers keep space free for one merge of the
  // largest size, so a larger one could wait for ever.
  const bool can_start = memory <= shared.max_segment_bytes() || VW_PLANT("engine.merge_larger_than_the_free_memory");
  return bytes <= shared.max_segment_bytes() && rows <= shared.options.max_segment_rows && can_start;
}

// The eight smallest of the lowest level that has eight. None if they are too large together.
std::vector<LiveSegment> choose_level(const std::vector<LiveSegment>& usable, const store::Schema& schema,
                                      const Shared& shared) {
  std::map<uint32_t, std::vector<LiveSegment>> levels;
  for (const LiveSegment& segment : usable) levels[level_of(segment.entry.bytes)].push_back(segment);
  for (auto& [level, segments] : levels) {
    if (segments.size() < kMergeSegments) continue;
    std::ranges::stable_sort(segments, {}, [](const LiveSegment& s) { return live_bytes(s); });
    segments.resize(kMergeSegments);
    if (fit_together(segments, schema, shared) || VW_PLANT("engine.merge_without_limit")) return segments;
  }
  return {};
}

// Deleted data must leave the disk also if the budget is full. So a rewrite that must go takes the
// memory that it needs, and the stats show a use above the limit. One worker builds all rewrites, one
// after the other, so at most one of them does this at a time. Any other merge waits.
Result<Reservation> reserve_memory(Shared& shared, uint64_t bytes, bool must_go) {
  if (must_go && !VW_PLANT("engine.purge_waits_for_the_budget")) return shared.budget->force(bytes);
  if (VW_PLANT("engine.merge_without_memory")) bytes = 0;
  // The space that deletes need stays free.
  auto memory = shared.budget->reserve(bytes, shared.options.memory_budget / 64);
  if (!memory.ok()) return memory.status().with_context("a merge has not started");
  return memory;
}

}  // namespace

std::vector<LiveSegment> choose_sources(const Collection& collection, MergeRule rule, const Shared& shared,
                                        uint64_t now_ms, const std::function<bool(const LiveSegment&)>& may_use) {
  std::vector<LiveSegment> usable;
  for (const LiveSegment& segment : collection.segments) {
    if (may_use(segment)) usable.push_back(segment);
  }
  if (rule == MergeRule::kLevel) return choose_level(usable, *collection.schema, shared);
  for (const LiveSegment& segment : usable) {
    const bool wanted = rule == MergeRule::kMustGo
                            ? must_go(segment, *collection.schema, shared.options.purge_age_ms, now_ms)
                            : many_marks(segment);
    if (wanted) return {segment};
  }
  return {};
}

Result<RewriteResult> build_rewrite(Shared& shared, Rewrite work) {
  RewriteResult out;
  std::vector<Pick> picks;
  uint64_t needed = 0;
  for (const LiveSegment& source : work.sources) {
    std::vector<uint32_t>& rows = out.rows.emplace_back();
    source.file->visible_rows(work.seq, source.entry.row_count).for_each([&](uint32_t row) { rows.push_back(row); });
    if (rows.empty()) continue;
    picks.push_back({source.file.get(), rows});
    needed += build_memory(*source.file, rows.size(), *work.schema);
  }
  if (!picks.empty()) {
    // The old segments keep their memory until no snapshot uses them.
    VW_ASSIGN(const Reservation memory, reserve_memory(shared, needed, work.must_go));
    VW_ASSIGN(const uint64_t free_disk, shared.env.fs.free_space(shared.folder));
    if (free_disk < live_bytes(work) + shared.options.min_free_for_deletes) {
      return Status(Code::kResourceExhausted, "the disk has too little space for a merge");
    }
    VW_ASSIGN(out.segment, write_new_segment(shared, *work.schema, shared.take_file_number(), picks));
  }
  out.work = std::move(work);
  return out;
}

void discard(Shared& shared, const RewriteResult& result) {
  if (VW_PLANT("engine.discarded_part_stays") || VW_PLANT("engine.purge_misses_a_failed_file")) return;
  if (!result.segment.has_value()) return;
  shared.unused.add(store::file_name(store::FileKind::kSegment, result.segment->entry.number));
}

}  // namespace vw
