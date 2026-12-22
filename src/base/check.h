// Stops the process when our own code broke a rule.
// Promise: the code after VW_CHECK(x) runs only if x is true, in every build.
//
// This is for mistakes of the programmer. Bad input from a user or a file gives a Status.
// Stopping is better than going on: with damaged memory, a database can write bad data over
// good data. After a stop, the log still holds every confirmed request.
#pragma once

namespace vw {
[[noreturn]] void check_failed(const char* rule, const char* file, int line);
}  // namespace vw

#define VW_CHECK(rule) ((rule) ? static_cast<void>(0) : ::vw::check_failed(#rule, __FILE__, __LINE__))
