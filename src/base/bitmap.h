// A fixed-size set of row or slot numbers.
// Promise: bits outside the size are always zero, so count() and the loops never see them.
#pragma once

#include <bit>
#include <cstdint>
#include <vector>

namespace vw {

class Bitmap {
 public:
  Bitmap() = default;
  explicit Bitmap(uint32_t size, bool value = false);

  uint32_t size() const { return size_; }
  bool test(uint32_t i) const { return ((words_[i / 64] >> (i % 64)) & 1U) != 0; }
  void set(uint32_t i) { words_[i / 64] |= uint64_t{1} << (i % 64); }
  void clear(uint32_t i) { words_[i / 64] &= ~(uint64_t{1} << (i % 64)); }
  uint32_t count() const;

  // Both sides must have the same size.
  Bitmap& operator&=(const Bitmap& other);
  Bitmap& operator|=(const Bitmap& other);
  void flip();
  friend bool operator==(const Bitmap&, const Bitmap&) = default;

  // Calls f(number) for each set bit, from low to high.
  template <class F>
  void for_each(F f) const {
    for (size_t w = 0; w < words_.size(); ++w) {
      for (uint64_t bits = words_[w]; bits != 0; bits &= bits - 1) {
        f(static_cast<uint32_t>(w * 64) + static_cast<uint32_t>(std::countr_zero(bits)));
      }
    }
  }
  const std::vector<uint64_t>& words() const { return words_; }

 private:
  void clear_tail();
  uint32_t size_ = 0;
  std::vector<uint64_t> words_;
};

}  // namespace vw
