// The end of the server program by Ctrl-C (SIGINT) or `kill` (SIGTERM).
// Promise: the first signal starts a clean stop. A second one ends the program at once, which loses
// no confirmed write either.
#pragma once

#include <signal.h>

namespace vw::server {

class StopSignals {
 public:
  // Create it before the program starts any thread: threads take over what their creator blocks,
  // and only a signal that every thread blocks waits for wait().
  StopSignals();
  // Returns after the first signal.
  void wait();

 private:
  sigset_t signals_;
};

}  // namespace vw::server
