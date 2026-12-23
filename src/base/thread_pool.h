// A few worker threads for work that splits into independent parts.
// Promise: parallel_for returns only after every part has finished. The calling thread works
// too, so a pool with 0 workers runs everything on the caller, in order. Tests use that.
// A part can fail with an exception, and std::bad_alloc is the only one we expect. Then no more
// parts begin, and the caller gets the first exception after every thread has left `body`. The
// constructor passes on that a thread could not start, after it has ended the others.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace vw {

class ThreadPool {
 public:
  explicit ThreadPool(unsigned workers);
  ~ThreadPool();
  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  unsigned workers() const { return static_cast<unsigned>(threads_.size()); }
  // Calls body(begin, end) for pieces of at most `grain` numbers that together cover 0..count.
  void parallel_for(uint64_t count, uint64_t grain, const std::function<void(uint64_t, uint64_t)>& body);

 private:
  struct Job;
  void run();
  void stop();
  static void work_on(Job& job);

  std::mutex mutex_;  // protects jobs_ and stopping_
  std::condition_variable wake_;
  std::deque<std::shared_ptr<Job>> jobs_;
  bool stopping_ = false;
  std::vector<std::thread> threads_;
};

}  // namespace vw
