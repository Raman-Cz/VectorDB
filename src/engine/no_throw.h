// Failed allocations and threads that cannot start.
// Promise: no exception leaves a public function of the engine. It becomes kResourceExhausted, and
// the caller can try again later.
// Design: docs/DESIGN.md section 8, "No memory".
#pragma once

#include <exception>
#include <system_error>

#include "base/status.h"

namespace vw {

// Both texts are short enough to need no memory themselves (at most 15 bytes).
inline Status no_memory() { return {Code::kResourceExhausted, "out of memory"}; }
inline Status no_threads() { return {Code::kResourceExhausted, "no more threads"}; }

// Runs `work`, which returns a Status or a Result.
template <typename Work>
auto no_throw(const Work& work) -> decltype(work()) {
  try {
    return work();
  } catch (const std::system_error&) {
    return no_threads();
  } catch (const std::exception&) {
    return no_memory();
  }
}

}  // namespace vw
