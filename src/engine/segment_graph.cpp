// Graph files of a segment. The container of kind 3 has one section "graph": a version (1), the file
// number of the segment (8), the vector field (4), and then the bytes of index::Graph. The number and
// the field are there because a graph for other vectors would give poor answers without any sign.
#include "base/plant.h"
#include "engine/segment_rows.h"
#include "store/container.h"

namespace vw {
namespace {

constexpr uint8_t kVersion = 1;
const std::string kSection = "graph";

// The file is closed again at the end, before the graph is made from the bytes.
Result<Bytes> read_graph_file(Fs& fs, const std::string& folder, const store::FileIdentity& identity) {
  VW_ASSIGN(auto file, fs.open_read(join_path(folder, store::file_name(identity.kind, identity.number))));
  VW_ASSIGN(const auto container, store::ContainerReader::open(std::move(file), identity));
  return container.read(kSection);
}

}  // namespace

Result<Bytes> Segment::build_graph(uint32_t field, ThreadPool& pool, const std::atomic<bool>* cancel) const {
  const SegmentVectors* vectors = rows_->vectors_of(field);
  if (vectors == nullptr) return invalid("segment " + std::to_string(number()) + " has no vector in this field");
  VW_ASSIGN(const index::Graph graph,
            index::Graph::build(vectors->set, vectors->codes, index::GraphParams(), pool, cancel));
  ByteWriter out;
  out.put(kVersion);
  out.put(number());
  out.put(field);
  graph.write(out);
  return out.take();
}

Result<uint64_t> write_graph_file(Fs& fs, const std::string& folder, const store::Id16& database_id, uint64_t number,
                                  ByteSpan graph) {
  VW_ASSIGN(auto file, fs.create(join_path(folder, store::file_name(store::FileKind::kGraph, number))));
  store::ContainerWriter out(std::move(file), {store::FileKind::kGraph, database_id, number});
  VW_TRY(out.add_section(kSection, graph));
  VW_TRY(out.finish());
  return out.size();
}

Result<std::shared_ptr<Segment>> Segment::with_graph(Fs& fs, const std::string& folder, uint32_t field,
                                                     uint64_t file_number) const {
  const std::string name = store::file_name(store::FileKind::kGraph, file_number);
  const SegmentVectors* vectors = rows_->vectors_of(field);
  if (vectors == nullptr) return invalid("segment " + std::to_string(number()) + " has no vector in this field");
  VW_ASSIGN(const Bytes bytes, read_graph_file(fs, folder, {store::FileKind::kGraph, rows_->database_id, file_number}));
  ByteReader in(bytes);
  if (in.get<uint8_t>() != kVersion) return damaged(name + ": unknown version of a graph file");
  const auto segment = in.get<uint64_t>();
  const auto of_field = in.get<uint32_t>();
  if ((segment != number() || of_field != field) && !VW_PLANT("engine.graph_of_other_segment_accepted")) {
    return damaged(name + ": the graph belongs to segment " + std::to_string(segment) + ", field " +
                   std::to_string(of_field));
  }
  auto graph = index::Graph::read(in.get_bytes(in.remaining()), vectors->codes);
  if (!graph.ok()) return graph.status().with_context(name);
  auto out = std::make_shared<Segment>(Token(), rows_, marks_);
  if (!VW_PLANT("engine.second_graph_drops_the_first")) out->graphs_ = graphs_;
  out->graphs_[field] = {file_number, std::make_shared<const index::Graph>(std::move(graph).value())};
  return out;
}

std::map<uint32_t, uint64_t> Segment::graph_files() const {
  std::map<uint32_t, uint64_t> files;
  for (const auto& [field, graph] : graphs_) files.emplace(field, graph.first);
  return files;
}

bool Segment::graph_trusted(uint32_t field) const {
  const auto graph = graphs_.find(field);
  return graph != graphs_.end() && graph->second.second->trusted();
}

}  // namespace vw
