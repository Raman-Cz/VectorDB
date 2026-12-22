#include "engine/graph_job.h"

#include <utility>

#include "base/plant.h"

namespace vw {
namespace {

void give_up(Shared& shared, uint64_t number) {
  if (VW_PLANT("engine.graph_file_stays")) return;
  shared.unused.add(store::file_name(store::FileKind::kGraph, number));
}

}  // namespace

std::optional<GraphBuild> choose_graph(const Collection& collection, const Shared& shared, uint64_t first_new_file,
                                       const std::function<bool(const LiveSegment&)>& may_use) {
  const uint32_t least = shared.options.graph_min_rows;
  for (const LiveSegment& segment : collection.segments) {
    if (segment.entry.row_count < least || !may_use(segment)) continue;
    for (const store::VectorField& field : collection.schema->vectors) {
      const auto graph = segment.entry.graphs.find(field.id);
      if (graph != segment.entry.graphs.end()) {
        const bool tried = graph->second >= first_new_file && !VW_PLANT("engine.untrusted_graph_built_for_ever");
        if (segment.file->graph_trusted(field.id) || tried) continue;
      }
      const uint32_t vectors = segment.file->with_vector(field.id, segment.entry.row_count).count();
      if (vectors > 0 && vectors >= least) return GraphBuild{segment, field.id};
    }
  }
  return std::nullopt;
}

Result<GraphResult> build_graph(Shared& shared, GraphBuild work, const std::atomic<bool>& cancel) {
  Reservation memory;
  if (!VW_PLANT("engine.graph_without_memory")) {
    VW_ASSIGN(memory, shared.budget->reserve(work.segment.entry.row_count * kGraphBuildBytes, shared.options.memory_budget / 64));
  }
  VW_ASSIGN(const Bytes graph, work.segment.file->build_graph(work.field, shared.pool, &cancel));
  if (shared.health.read_only()) return shared.health.error();
  GraphResult out;
  out.number = shared.take_file_number();
  const auto written = write_graph_file(shared.env.fs, shared.folder, shared.database_id, out.number, graph);
  if (!written.ok()) {
    if (written.status().code() == Code::kResourceExhausted) {
      give_up(shared, out.number);
    } else {
      shared.health.stop_writing(written.status());
    }
    return written.status();
  }
  auto file = work.segment.file->with_graph(shared.env.fs, shared.folder, work.field, out.number);
  if (!file.ok()) {  // only a read has failed, so the file can go
    give_up(shared, out.number);
    return file.status().with_context("read a new graph again");
  }
  out.segment = work.segment;
  out.segment.file = std::move(file).value();
  out.segment.entry.graphs[work.field] = out.number;
  const uint64_t all = out.segment.file->memory_bytes();
  const uint64_t rows = work.segment.memory->bytes.bytes();
  out.segment.graph_memory = std::make_shared<const Share>(Share{shared.budget, shared.budget->force(all > rows ? all - rows : 0)});
  out.work = std::move(work);
  return out;
}

void discard(Shared& shared, const GraphResult& result) { give_up(shared, result.number); }

}  // namespace vw
