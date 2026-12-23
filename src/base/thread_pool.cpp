#include "base/thread_pool.h"

#include <algorithm>
#include <atomic>
#include <exception>

#include "base/plant.h"

namespace vw {

struct ThreadPool::Job {
  uint64_t count = 0;
  uint64_t grain = 1;
  const std::function<void(uint64_t, uint64_t)>* body = nullptr;
  std::atomic<uint64_t> next{0};
  std::mutex mutex;  // protects active and error
  std::condition_variable done;
  unsigned active = 0;  // threads inside work_on, without the caller
  std::exception_ptr error;  // the first one
};

ThreadPool::ThreadPool(unsigned workers) {
  try {
    threads_.reserve(workers);
    for (unsigned i = 0; i < workers; ++i) threads_.emplace_back([this] { run(); });
  } catch (...) {
    stop();  // the destructor does not run for an object that was never complete
    std::rethrow_exception(std::current_exception());
  }
}

ThreadPool::~ThreadPool() { stop(); }

void ThreadPool::stop() {
  {
    std::lock_guard guard(mutex_);
    stopping_ = true;
  }
  wake_.notify_all();
  for (std::thread& t : threads_) t.join();
}

void ThreadPool::work_on(Job& job) {
  while (true) {
    const uint64_t begin = job.next.fetch_add(job.grain);
    if (begin >= job.count) return;
    try {
      (*job.body)(begin, std::min(begin + job.grain, job.count));
    } catch (...) {
      job.next = job.count;  // nothing is left to hand out
      std::lock_guard guard(job.mutex);
      if (job.error == nullptr) job.error = std::current_exception();
    }
  }
}

void ThreadPool::run() {
  while (true) {
    std::shared_ptr<Job> job;
    {
      std::unique_lock lock(mutex_);
      wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
      if (stopping_) return;
      job = jobs_.front();
      if (job->next.load() >= job->count) {  // nothing left to hand out
        jobs_.pop_front();
        continue;
      }
      std::lock_guard guard(job->mutex);
      ++job->active;
    }
    work_on(*job);
    {
      std::lock_guard guard(job->mutex);
      --job->active;
    }
    job->done.notify_all();
  }
}

void ThreadPool::parallel_for(uint64_t count, uint64_t grain, const std::function<void(uint64_t, uint64_t)>& body) {
  if (count == 0) return;
  auto job = std::make_shared<Job>();
  job->count = count;
  job->grain = std::max<uint64_t>(grain, 1);
  job->body = &body;
  if (!threads_.empty() && count > job->grain) {
    {
      std::lock_guard guard(mutex_);
      jobs_.push_back(job);
    }
    wake_.notify_all();
  }
  work_on(*job);
  {
    // After this block no worker can start on the job, so `body` may go away.
    std::lock_guard guard(mutex_);
    std::erase(jobs_, job);
  }
  std::unique_lock lock(job->mutex);
  const bool too_early = job->error != nullptr && VW_PLANT("base.failed_caller_leaves_too_early");
  job->done.wait(lock, [&] { return job->active == 0 || too_early; });
  if (job->error != nullptr) std::rethrow_exception(job->error);
}

}  // namespace vw
