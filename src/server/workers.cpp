#include "server/workers.h"

#include "base/plant.h"

namespace vw::server {

Workers::Workers(size_t max_threads, size_t max_waiting) : max_threads_(max_threads), max_waiting_(max_waiting) {
  threads_.reserve(max_threads);  // so that later only the start of a thread can fail
}

bool Workers::enqueue(std::function<void()> job) {
  {
    std::lock_guard lock(mutex_);
    if (ending_ || (waiting_.size() >= max_waiting_ && !VW_PLANT("server.any_number_may_wait"))) return false;
    try {
      waiting_.push_back(std::move(job));
    } catch (...) {
      return false;
    }
    if (free_threads_ < waiting_.size() && threads_.size() < max_threads_) {
      try {
        threads_.emplace_back([this] { work(); });
      } catch (...) {
        // The threads that exist do the job later. Without any, nobody would.
        if (threads_.empty()) {
          waiting_.pop_back();
          return false;
        }
      }
    }
  }
  changed_.notify_one();
  return true;
}

void Workers::shutdown() {
  {
    std::lock_guard lock(mutex_);
    ending_ = true;
  }
  changed_.notify_all();
  for (std::thread& thread : threads_) {
    if (thread.joinable()) thread.join();
  }
}

void Workers::work() {
  std::unique_lock lock(mutex_);
  while (true) {
    ++free_threads_;
    changed_.wait(lock, [&] { return ending_ || !waiting_.empty(); });
    --free_threads_;
    if (waiting_.empty()) return;
    std::function<void()> job = std::move(waiting_.front());
    waiting_.pop_front();
    lock.unlock();
    try {
      job();
    } catch (...) {
      // Almost certainly no memory. The job owns its connection, and closes it now.
      if (VW_PLANT("server.worker_without_catch")) throw;
    }
    job = nullptr;  // before the lock, because this can close a connection
    lock.lock();
  }
}

}  // namespace vw::server
