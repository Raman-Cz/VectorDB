#include "base/bitmap.h"

#include "base/check.h"

namespace vw {

Bitmap::Bitmap(uint32_t size, bool value)
    : size_(size), words_((static_cast<size_t>(size) + 63) / 64, value ? ~uint64_t{0} : 0) {
  clear_tail();
}

void Bitmap::clear_tail() {
  if (size_ % 64 != 0) words_.back() &= (uint64_t{1} << (size_ % 64)) - 1;
}

uint32_t Bitmap::count() const {
  uint32_t total = 0;
  for (uint64_t word : words_) total += static_cast<uint32_t>(std::popcount(word));
  return total;
}

Bitmap& Bitmap::operator&=(const Bitmap& other) {
  VW_CHECK(size_ == other.size_);
  for (size_t i = 0; i < words_.size(); ++i) words_[i] &= other.words_[i];
  return *this;
}

Bitmap& Bitmap::operator|=(const Bitmap& other) {
  VW_CHECK(size_ == other.size_);
  for (size_t i = 0; i < words_.size(); ++i) words_[i] |= other.words_[i];
  return *this;
}

void Bitmap::flip() {
  for (uint64_t& word : words_) word = ~word;
  clear_tail();
}

}  // namespace vw
