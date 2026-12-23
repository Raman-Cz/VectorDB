// Lets a chosen allocation of the whole program fail. The operators below replace the ones of the
// standard library, so exactly one .cpp file of a test program includes this header.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>

namespace vw::test {

inline std::atomic<int64_t> allocations_left{INT64_MAX};
inline std::atomic<int64_t> failures_left{0};

// Only allocations of threads with `counted` can fail. Every thread starts with true.
inline thread_local bool counted = true;

class Counting {
 public:
  explicit Counting(bool on) : before_(counted) { counted = on; }
  ~Counting() { counted = before_; }
  Counting(const Counting&) = delete;
  Counting& operator=(const Counting&) = delete;

 private:
  bool before_;
};

// While it lives, allocation number `number` from now on fails, counted from 1 over all threads,
// and so do the next `times - 1` ones.
class FailingNew {
 public:
  explicit FailingNew(int64_t number, int64_t times = 1) {
    failures_left = times;
    allocations_left = number;
  }
  ~FailingNew() {
    allocations_left = INT64_MAX;
    failures_left = 0;
  }
  FailingNew(const FailingNew&) = delete;
  FailingNew& operator=(const FailingNew&) = delete;
  // False: the program made fewer allocations than that.
  static bool happened() { return allocations_left.load() <= 0; }
};

inline void* allocate(std::size_t bytes) {
  if (counted && allocations_left.fetch_sub(1) <= 1 && failures_left.fetch_sub(1) > 0) throw std::bad_alloc();
  void* memory = std::malloc(bytes == 0 ? 1 : bytes);
  if (memory == nullptr) throw std::bad_alloc();
  return memory;
}

}  // namespace vw::test

void* operator new(std::size_t bytes) { return vw::test::allocate(bytes); }
void* operator new[](std::size_t bytes) { return vw::test::allocate(bytes); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
