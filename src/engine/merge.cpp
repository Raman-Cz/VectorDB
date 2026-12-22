#include "engine/merge.h"

#include <algorithm>
#include <map>
#include <utility>

#include "base/plant.h"
#include "engine/flush.h"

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

// The eight smallest of the lowest level that has eight. None if they are too large together.
std::vector<LiveSegment> choose_level(const std::vector<LiveSegment>& usable, const Shared& shared) {
  std::map<uint32_t, std::vector<LiveSegment>> levels;
  for (const LiveSegment& segment : usable) levels[level_of(segment.entry.bytes)].push_back(segment);
  for (auto& [level, segments] : levels) {
    if (segments.size() < kMergeSegments) continue;
    std::ranges::stable_sort(segments, {}, [](const LiveSegment& s) { return live_bytes(s); });
    segments.resize(kMergeSegments);
    uint64_t bytes = 0;
    uint64_t rows = 0;
    for (const LiveSegment& segment : segments) {
      bytes += live_bytes(segment);
      rows += segment.entry.row_count - segment.file->marked_count();
    }
    if (VW_PLANT("engine.merge_without_limit") || (bytes <= shared.max_segment_bytes() && rows <= shared.options.max_segment_rows)) return segments;
  }
  return {};
}

}  // namespace

std::vector<LiveSegment> choose_sources(const Collection& collection, MergeRule rule, const Shared& shared, uint64_t now_ms,
                                        const std::function<bool(const LiveSegment&)>& may_use) {
  std::vector<LiveSegment> usable;
  for (const LiveSegment& segment : collection.segments) {
    if (may_use(segment)) usable.push_back(segment);
  }
  if (rule == MergeRule::kLevel) return choose_level(usable, shared);
  for (const LiveSegment& segment : usable) {
    const bool wanted = rule == MergeRule::kMustGo ? must_go(segment, *collection.schema, shared.options.purge_age_ms, now_ms) : many_marks(segment);
    if (wanted) return {segment};
  }
  return {};
}

Result<RewriteResult> build_rewrite(Shared& shared, Rewrite work) {
  // The share for the new segment. The old ones keep theirs until no snapshot uses them. The space
  // that deletes need stays free.
  Reservation memory;
  if (!VW_PLANT("engine.merge_without_memory")) {
    VW_ASSIGN(memory, shared.budget->reserve(live_bytes(work), shared.options.memory_budget / 64));
  }
  RewriteResult out;
  std::vector<Pick> picks;
  uint64_t count = 0;
  for (const LiveSegment& source : work.sources) {
    std::vector<uint32_t>& rows = out.rows.emplace_back();
    source.file->visible_rows(work.seq, source.entry.row_count).for_each([&](uint32_t row) { rows.push_back(row); });
    count += rows.size();
    if (!rows.empty()) picks.push_back({source.file.get(), rows});
  }
  if (count > 0) {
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
  if (!result.segment.has_value() || VW_PLANT("engine.discarded_part_stays") || VW_PLANT("engine.purge_misses_a_failed_file")) return;
  shared.unused.add(store::file_name(store::FileKind::kSegment, result.segment->entry.number));
}

}  // namespace vw
