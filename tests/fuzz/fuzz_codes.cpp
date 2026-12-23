// Target "codes": the bytes of a code set, and vectors with hostile numbers.
// - A code set that is read gives the same bytes again, and no code can make a scan leave its rows.
// - Codes that CodeSet::build() made never hide a row: with and without them, the hits are equal.
#include <algorithm>

#include "base/thread_pool.h"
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
  const Vectors vectors = make_vectors(c, part("vectors"));
  const Bitmap allowed = allowed_rows(c);
  index::SearchOptions options;
  options.k = c.k;
  options.allowed = c.only_every == 0 ? nullptr : &allowed;

  const auto exact = index::scan(vectors.set, nullptr, vectors.query, options);
  VW_CHECK(exact.ok() && exact->hits.size() == std::min(c.k, allowed.count()));
  check_hits(exact.value(), vectors, options);
  ThreadPool pool(0);
  const index::CodeSet right = index::CodeSet::build(vectors.set, pool);
  const auto same = index::scan(vectors.set, &right, vectors.query, options);
  VW_CHECK(same.ok() && std::ranges::equal(same->hits, exact->hits, [](const index::Hit& a, const index::Hit& b) {
    return a.slot == b.slot && a.score == b.score;
  }));

  const auto codes = index::CodeSet::read(part("codes"), c.count, c.dim, c.metric);
  if (!codes.ok()) {
    VW_CHECK(codes.status().code() == Code::kDamaged);
    return 0;
  }
  ByteWriter again;
  codes->write(again);
  VW_CHECK(std::ranges::equal(again.span(), part("codes")));
  const auto found = index::scan(vectors.set, &codes.value(), vectors.query, options);
  VW_CHECK(found.ok());
  check_hits(found.value(), vectors, options);
  return 0;
}
