// The working memory of graph walks, when there is no memory.
#include <cstdint>
#include <new>
#include <optional>

#include "failing_new.h"
#include "index/scratch.h"
#include "doctest/doctest.h"

using namespace vw::index;
using vw::test::FailingNew;

TEST_CASE("scratch memory comes back without an allocation, and a failed take changes nothing") {
  ScratchPool pool;
  // Lease cannot move, so it is built in its place.
  struct Take {
    ScratchPool& pool;
    operator ScratchPool::Lease() const { return pool.take(); }
  };
  for (int round = 0; round < 3; ++round) {
    std::optional<ScratchPool::Lease> first;
    std::optional<ScratchPool::Lease> second;
    for (int64_t number = 1; !first.has_value(); ++number) {
      REQUIRE(number < 10);
      const FailingNew one(number);
      try {
        first.emplace(Take{pool});
      } catch (const std::bad_alloc&) {
      }
    }
    second.emplace(Take{pool});
    CHECK(&**first != &**second);
    const FailingNew all(1, INT64_MAX);
    first.reset();  // an exception here would end the program
    second.reset();
  }
}
