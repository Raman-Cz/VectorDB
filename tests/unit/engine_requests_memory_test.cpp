// The memory of a log group with very many small requests, at the open and in the check.
#include <algorithm>

#include "engine/request.h"
#include "engine_test_heap.h"
#include "test_util.h"

using namespace vw;
using namespace vw::test;

TEST_CASE("a log group with a million small requests is read in constant memory") {
  constexpr uint32_t kCount = 1'000'000;
  ByteWriter payload;
  for (uint32_t i = 0; i < kCount; ++i) write_request(payload, DropCollection{i + 1});
  const uint64_t before = heap_in_use();
  uint64_t highest = 0;
  uint64_t next = 1;
  const Status done = for_each_request(payload.span(), kCount, [&](const Request& request) {
    CHECK_FALSE(std::get<DropCollection>(request).collection != next);
    if (++next % 1000 == 0) highest = std::max(highest, heap_in_use());
    return Status();
  });
  REQUIRE_OK(done);
  CHECK(next == kCount + 1);
  if (before == 0) return;  // no numbers with a sanitizer
  CHECK(highest <= before + (uint64_t{1} << 20));
  const auto all = read_requests(payload.span(), kCount);
  MESSAGE("a group of " << payload.span().size() / 1'000'000 << " MB: all requests at once take " << (heap_in_use() - before) / 1'000'000 << " MB");
}
