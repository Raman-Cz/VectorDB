// For the targets whose input is a list of sections (see pack() in fuzz_sections.h).
#include <algorithm>

#include "fuzz_mutations.h"

using namespace vw;
using namespace vw::fuzz;

extern "C" size_t LLVMFuzzerCustomMutator(uint8_t* data, size_t size, size_t max_size, unsigned int seed) {
  Rng random(seed);
  Sections sections = unpack({data, size});
  const size_t changes = 1 + pick(random, 3);
  for (size_t i = 0; i < changes; ++i) change_sections(sections, random, max_size - std::min(size, max_size));
  return give_back(pack(sections), data, size, max_size);
}

extern "C" size_t LLVMFuzzerCustomCrossOver(const uint8_t* data, size_t size, const uint8_t* other, size_t other_size,
                                            uint8_t* out, size_t max_size, unsigned int seed) {
  Rng random(seed);
  Sections sections = unpack({data, size});
  cross_sections(sections, unpack({other, other_size}), random);
  return give_back(pack(sections), out, 0, max_size);
}
