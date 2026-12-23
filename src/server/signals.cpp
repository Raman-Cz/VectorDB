#include "server/signals.h"

#include "base/plant.h"

namespace vw::server {

StopSignals::StopSignals() {
  sigemptyset(&signals_);
  sigaddset(&signals_, SIGINT);
  sigaddset(&signals_, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &signals_, nullptr);
}

void StopSignals::wait() {
  int signal = 0;
  while (sigwait(&signals_, &signal) != 0) {
  }
  // A user who does not want to wait for the clean stop sends a second signal. It ends the program.
  if (!VW_PLANT("cli.second_signal_ignored")) pthread_sigmask(SIG_UNBLOCK, &signals_, nullptr);
}

}  // namespace vw::server
