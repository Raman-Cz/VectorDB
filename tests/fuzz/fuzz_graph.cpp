// Target "graph": the bytes of a graph and of its codes, over legal vectors.
// A graph that is read gives the same bytes again. A search in it returns only allowed rows with
// the scores of full vectors, and keeps its work limit.
#include <algorithm>

#include "fuzz_vectors.h"

using namespace vw;
using namespace vw::fuzz;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Sections sections = unpack({data, size});
  const auto part = [&](const char* name) {
    const Section* section = find(sections, name);
    return section == nullptr ? ByteSpan() : ByteSpan(section->bytes);
  };
  const VectorCase c = VectorCase::read(part("params"));
  const Vectors vectors = make_vectors(c);
  // The codes from the input if they are valid. Otherwise the right ones, so that the graph is still read.
  auto codes = index::CodeSet::read(part("codes"), c.count, c.dim, c.metric);
  if (!codes.ok()) {
    ThreadPool pool(0);
    codes = index::CodeSet::build(vectors.set, pool);
  }
  const auto graph = index::Graph::read(part("graph"), codes.value());
  if (!graph.ok()) {
    VW_CHECK(graph.status().code() == Code::kDamaged);
    return 0;
  }
  ByteWriter again;
  graph->write(again);
  VW_CHECK(std::ranges::equal(again.span(), part("graph")));
  VW_CHECK(graph->nodes() <= c.count && graph->unreachable() <= graph->nodes());

  const Bitmap allowed = allowed_rows(c);
  index::SearchOptions options;
  options.k = c.k;
  options.allowed = c.only_every == 0 ? nullptr : &allowed;
  for (const uint64_t work_limit : {uint64_t{c.work_limit}, UINT64_MAX}) {
    const auto found = search_graph(graph.value(), vectors.set, codes.value(), vectors.query, c.effort, work_limit, options);
    if (!found.ok()) {
      VW_CHECK(found.status().code() == Code::kInvalidArgument);  // for example an effort of 0
      continue;
    }
    if (found->gave_up) VW_CHECK(found->hits.empty() && work_limit != UINT64_MAX);
    if (!found->gave_up && c.k > 0) VW_CHECK(found->visited + graph->unreachable() <= work_limit);
    check_hits(found.value(), vectors, options, graph->nodes() < c.count);
  }
  return 0;
}
