#include "base/check.h"

#include <cstdio>
#include <cstdlib>

namespace vw {

void check_failed(const char* rule, const char* file, int line) {
  std::fprintf(stderr, "vecwell stopped: the rule \"%s\" was broken at %s:%d\n", rule, file, line);
  std::abort();
}

}  // namespace vw
