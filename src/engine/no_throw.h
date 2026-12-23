// Failed allocations and threads that cannot start.
// Promise: no exception leaves a public function or a thread of the engine. It becomes
// kResourceExhausted, and the same work can be tried again later. Only in the middle of a change it
// is kOutcomeUnknown, and the database only reads from then on: log and memory could differ.
// Design: docs/DESIGN.md section 8, "No memory".
#pragma once

#include <exception>
#include <system_error>

#include "base/plant.h"
#include "base/status.h"

namespace vw {

// Both texts are short enough to need no memory themselves (at most 15 bytes).
inline Status no_memory() { return {Code::kResourceExhausted, "out of memory"}; }
inline Status no_threads() { return {Code::kResourceExhausted, "no more threads"}; }

// Runs `work`, which returns a Status or a Result. For work that has changed nothing if it fails.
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

// For a write or sync that must not be repeated, and for the changes in memory that belong to it.
template <typename Work>
Status in_change(const Work& work) {
  try {
    return work();
  } catch (const std::exception&) {
    if (VW_PLANT("engine_memory.a_change_cut_short_goes_on")) return no_memory();
    return {Code::kOutcomeUnknown, "out of memory"};
  }
}

// A copy that never fails. Without memory, it keeps the code and loses the text.
inline Status copy_of(const Status& status) noexcept {
  try {
    return status;
  } catch (const std::exception&) {
    return {status.code(), "out of memory"};
  }
}

}  // namespace vw
