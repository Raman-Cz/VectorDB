#include "engine/graph_job.h"

#include <utility>

#include "base/plant.h"
#include "engine/no_throw.h"

namespace vw {
namespace {

void give_up(Shared& shared, uint64_t number) {
  if (VW_PLANT("engine.graph_file_stays")) return;
  shared.unused.add(store::file_name(store::FileKind::kGraph, number));
}

// Sets `number` directly before the file begins.
Result<GraphResult> write_and_open(Shared& shared, GraphBuild& work, const Bytes& graph, uint64_t& number) {
  number = shared.take_file_number();
  GraphResult out;
  out.number = number;
  const auto written = write_graph_file(shared.env.fs, shared.folder, shared.database_id, number, graph);
  if (!written.ok()) {
    if (written.status().code() != Code::kResourceExhausted) shared.health.stop_writing(written.status());
    return written.status();
  }
  auto file = work.segment.file->with_graph(shared.env.fs, shared.folder, work.field, number);
  if (!file.ok()) return file.status().with_context("read a new graph again");  // only a read has failed
  out.segment = work.segment;
  out.segment.file = std::move(file).value();
  out.segment.entry.graphs[work.field] = number;
  const uint64_t all = out.segment.file->memory_bytes();
  const uint64_t rows = work.segment.memory->bytes.bytes();
  out.segment.graph_memory = std::make_shared<const Share>(Share{shared.budget, shared.budget->force(all > rows ? all - rows : 0)});
  out.work = std::move(work);
  return out;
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
  uint64_t number = 0;
  auto built = no_throw([&] { return write_and_open(shared, work, graph, number); });
  // After a failed write or sync nothing may be deleted any more.
  if (!built.ok() && number != 0 && !shared.health.read_only()) give_up(shared, number);
  return built;
}

void discard(Shared& shared, const GraphResult& result) { give_up(shared, result.number); }

}  // namespace vw
