// Builds the graph of one vector field in one segment, in a step of its own after the segment is
// published.
// Promise: the worker writes only one new file. Without the graph every answer is the same, only
// slower, so an error here never stops anything else.
// Design: docs/DESIGN.md sections 8 (one queue for all jobs) and 9 (graph).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include "engine/state.h"

namespace vw {

// The memory of a build for each row: the graph with its links, the bytes for the file, and the
// graph that is read back.
inline constexpr uint64_t kGraphBuildBytes = 600;

// The next graph that this collection needs: a large segment has none for a field. An untrusted one
// from before `first_new_file` gets one more try in each run of the engine. A second try with the
// same vectors would mostly end in the same way.
std::optional<GraphBuild> choose_graph(const Collection& collection, const Shared& shared, uint64_t first_new_file,
                                       const std::function<bool(const LiveSegment&)>& may_use);

// kResourceExhausted: the disk or the memory budget is full, or `cancel` is set. A failed write or
// sync ends the writing (Health). After an error, the file is in Shared::unused.
Result<GraphResult> build_graph(Shared& shared, GraphBuild work, const std::atomic<bool>& cancel);

// Puts the file of a graph that will not be published into Shared::unused.
void discard(Shared& shared, const GraphResult& result);

}  // namespace vw
