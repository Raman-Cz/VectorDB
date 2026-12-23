// Merges and rewrites: which segments, and the work of the worker.
// Promise: the worker writes only one new file, and it keeps exactly the rows that were visible at
// Rewrite::seq. A mark that comes later is copied by the committer when it publishes.
// Design: docs/DESIGN.md sections 6 (publishing) and 8 (merge).
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "engine/state.h"

namespace vw {

inline constexpr size_t kMergeSegments = 8;  // of one level

// What a rule wants. The first ones are more urgent.
enum class MergeRule {
  kMustGo,  // the oldest mark has reached the purge age, or a field was dropped
  kLevel,   // eight segments of one level
  kMarked,  // 20% of the rows are marked
};

// floor(log8(bytes / 32 MiB)), at least 0
uint32_t level_of(uint64_t bytes);
// The bytes of a segment without its marked rows, about.
uint64_t live_bytes(const LiveSegment& segment);
uint64_t live_bytes(const Rewrite& work);

// The segments that this rule joins or rewrites next, or none. `may_use` is false for a segment that
// has to wait after an error.
std::vector<LiveSegment> choose_sources(const Collection& collection, MergeRule rule, const Shared& shared,
                                        uint64_t now_ms, const std::function<bool(const LiveSegment&)>& may_use);

// kResourceExhausted: the disk or the memory budget is full. Rewrite::must_go: the budget is no reason
// to wait, and the use can go above the limit. The errors, and what happens to the file, are those of
// write_new_segment().
Result<RewriteResult> build_rewrite(Shared& shared, Rewrite work);

// Puts the file of a result that will not be published into Shared::unused.
void discard(Shared& shared, const RewriteResult& result);

}  // namespace vw
