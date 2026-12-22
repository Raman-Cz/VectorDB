// Asks the allocator how many bytes the program uses, to compare them with what a part reports.
// 0 where it cannot be known: under a sanitizer, or on a system without such a call.
#pragma once

#include <cstdint>

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define VW_NO_HEAP_NUMBERS 1
#endif
#endif

#if !defined(VW_NO_HEAP_NUMBERS) && defined(__APPLE__)
#include <malloc/malloc.h>
#elif !defined(VW_NO_HEAP_NUMBERS) && defined(__GLIBC__)
#include <malloc.h>
#endif

namespace vw::test {

inline uint64_t heap_in_use() {
#if !defined(VW_NO_HEAP_NUMBERS) && defined(__APPLE__)
  // Gives free blocks back first. Otherwise the allocator uses a large freed block again as a whole,
  // and a small object seems to take all of it.
  malloc_zone_pressure_relief(nullptr, 0);
  malloc_statistics_t numbers{};
  malloc_zone_statistics(nullptr, &numbers);
  return numbers.size_in_use;
#elif !defined(VW_NO_HEAP_NUMBERS) && defined(__GLIBC__)
  const struct mallinfo2 numbers = mallinfo2();
  return numbers.uordblks + numbers.hblkhd;
#else
  return 0;
#endif
}

}  // namespace vw::test
