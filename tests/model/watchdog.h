// Runs with threads only. The test clock stands still, but an engine with threads waits for time to
// pass, for example before it tries a failed flush again. So the clock moves while a call waits.
// A call that gets no answer for a minute hangs: then the program ends with a message.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

#include "model/watch_fs.h"

namespace vw::model {

class Watchdog {
 public:
  Watchdog(TestClock& clock, std::string run) : clock_(clock), run_(std::move(run)), thread_([this] { watch(); }) {}
  ~Watchdog() {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    wake_.notify_one();
    thread_.join();
  }
  Watchdog(const Watchdog&) = delete;
  Watchdog& operator=(const Watchdog&) = delete;

  void next_call() { ++calls_; }

 private:
  static constexpr auto kLook = std::chrono::milliseconds(20);
  static constexpr int kLooksUntilHang = 60 * 50;

  void watch() {
    std::unique_lock lock(mutex_);
    uint64_t last = calls_;
    for (int looks = 0; !wake_.wait_for(lock, kLook, [&] { return stop_; });) {
      if (calls_ != last) {
        last = calls_;
        looks = 0;
        continue;
      }
      clock_.advance(100);
      if (++looks < kLooksUntilHang) continue;
      std::fprintf(stderr, "HANG: call %llu gave no answer for a minute: %s\n", static_cast<unsigned long long>(last), run_.c_str());
      std::abort();
    }
  }

  TestClock& clock_;
  const std::string run_;
  std::atomic<uint64_t> calls_{0};
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stop_ = false;
  std::thread thread_;  // the last member, because it uses all others
};

}  // namespace vw::model
