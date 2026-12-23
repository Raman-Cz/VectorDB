// An operator new that fails once, at the moment and in the threads that a test chooses. The helper
// tests/failing_new.h counts over all threads. Here the test, the server and the engine share a
// program, and only one of them may fail. It replaces the operator of the whole program, so exactly
// one file of a test program includes it.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>

namespace vw::test {

enum class FailIn { kThisThread, kOtherThreads };

inline std::atomic<int64_t> g_until_failure = 0;  // 1 means the next one; 0 and less mean never
inline std::atomic<bool> g_fails_in_marked_thread = false;
inline thread_local bool t_marked = false;

// While it lives, allocation number `number` fails, counted from 1. Only one at a time.
class FailingNew {
 public:
  FailingNew(int64_t number, FailIn where) {
    t_marked = true;
    g_fails_in_marked_thread = where == FailIn::kThisThread;
    g_until_failure = number;
  }
  ~FailingNew() {
    g_until_failure = 0;
    t_marked = false;
  }
  FailingNew(const FailingNew&) = delete;
  FailingNew& operator=(const FailingNew&) = delete;
  static bool has_failed() { return g_until_failure <= 0; }
};

inline bool must_fail_now() {
  if (g_until_failure.load(std::memory_order_relaxed) <= 0 || t_marked != g_fails_in_marked_thread) return false;
  return g_until_failure.fetch_sub(1) == 1;
}

}  // namespace vw::test

void* operator new(size_t size) {
  void* const memory = vw::test::must_fail_now() ? nullptr : std::malloc(size == 0 ? 1 : size);
  if (memory == nullptr) throw std::bad_alloc();
  return memory;
}
void* operator new(size_t size, const std::nothrow_t&) noexcept {
  return vw::test::must_fail_now() ? nullptr : std::malloc(size == 0 ? 1 : size);
}
void* operator new(size_t size, std::align_val_t alignment) {
  void* memory = nullptr;
  if (vw::test::must_fail_now() || ::posix_memalign(&memory, static_cast<size_t>(alignment), size == 0 ? 1 : size) != 0) throw std::bad_alloc();
  return memory;
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { std::free(memory); }
void operator delete(void* memory, size_t, std::align_val_t) noexcept { std::free(memory); }
