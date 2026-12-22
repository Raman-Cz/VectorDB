// The largest single piece of memory that the test program asked for. The program has its own
// operator new for this, in store_container_size_test.cpp.
#pragma once

#include <cstdint>

namespace vw::test {

void forget_largest_request();
uint64_t largest_request();  // since the last call of forget_largest_request

}  // namespace vw::test
