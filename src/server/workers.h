// The threads that answer requests.
// Promise: no exception ends the program. The pool of the HTTP library cannot promise this: if there
// is no memory while it starts a thread, the program ends. A job that throws ends only itself.
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "httplib/httplib.h"

namespace vw::server {

class Workers final : public httplib::TaskQueue {
 public:
  // It starts a thread when a job finds none free, and keeps it. `max_waiting` jobs may wait.
  Workers(size_t max_threads, size_t max_waiting);
  ~Workers() override { shutdown(); }

  // False if too many jobs wait, or if there is no memory for this one.
  bool enqueue(std::function<void()> job) override;
  // Runs the jobs that wait, and then ends all threads.
  void shutdown() override;

 private:
  void work();

  const size_t max_threads_;
  const size_t max_waiting_;
  std::mutex mutex_;  // protects everything below
  std::condition_variable changed_;
  std::deque<std::function<void()>> waiting_;
  std::vector<std::thread> threads_;
  size_t free_threads_ = 0;
  bool ending_ = false;
};

}  // namespace vw::server
