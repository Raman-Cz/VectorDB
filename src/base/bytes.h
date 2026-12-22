// The only code that turns stored bytes into values and back. All integers are little-endian.
// Promise: ByteReader never reads outside its buffer. After the first failure every later read
// fails too, so a caller may read many values and check ok() once before it uses them.
// Design: docs/CODE_RULES.md rule 8.
#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace vw {

static_assert(std::endian::native == std::endian::little, "vecwell supports little-endian machines only");

using Bytes = std::vector<uint8_t>;
using ByteSpan = std::span<const uint8_t>;

inline ByteSpan as_bytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}
inline std::string_view as_text(ByteSpan bytes) {
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

class ByteWriter {
 public:
  template <class T>
    requires std::is_arithmetic_v<T>
  void put(T value) {
    const size_t at = out_.size();
    out_.resize(at + sizeof(T));
    std::memcpy(out_.data() + at, &value, sizeof(T));
  }
  void put_bytes(ByteSpan bytes) { out_.insert(out_.end(), bytes.begin(), bytes.end()); }
  // A length (32 bits) followed by the bytes.
  void put_string(std::string_view text);
  // An unsigned number in 1 to 10 bytes; small numbers take fewer bytes.
  void put_varint(uint64_t value);
  // Adds zeros until the size is a multiple of `alignment`.
  void pad_to(size_t alignment);
  // Replaces a value that was written earlier.
  template <class T>
    requires std::is_arithmetic_v<T>
  void patch(size_t at, T value) {
    std::memcpy(out_.data() + at, &value, sizeof(T));
  }

  size_t size() const { return out_.size(); }
  ByteSpan span() const { return out_; }
  Bytes take() { return std::move(out_); }

 private:
  Bytes out_;
};

class ByteReader {
 public:
  explicit ByteReader(ByteSpan bytes) : bytes_(bytes) {}

  template <class T>
    requires std::is_arithmetic_v<T>
  T get() {
    T value{};
    if (!has(sizeof(T))) return value;
    if constexpr (std::is_same_v<T, bool>) {
      value = bytes_[at_] != 0;  // copying any other byte into a bool is undefined behaviour
    } else {
      std::memcpy(&value, bytes_.data() + at_, sizeof(T));
    }
    at_ += sizeof(T);
    return value;
  }
  // An empty span if the bytes are not there.
  ByteSpan get_bytes(uint64_t count);
  std::string_view get_string(uint64_t max_length);
  uint64_t get_varint();
  // A 64-bit count of items that each take at least `min_item_size` bytes. A larger count than the
  // remaining bytes allow is a failure, so a damaged count can never cause a huge allocation.
  uint64_t get_count(uint64_t min_item_size);

  bool ok() const { return ok_; }
  bool at_end() const { return ok_ && at_ == bytes_.size(); }
  size_t position() const { return at_; }
  uint64_t remaining() const { return ok_ ? bytes_.size() - at_ : 0; }
  void fail() { ok_ = false; }

 private:
  bool has(uint64_t count) {
    if (!ok_ || count > bytes_.size() - at_) ok_ = false;
    return ok_;
  }

  ByteSpan bytes_;
  size_t at_ = 0;
  bool ok_ = true;
};

// a + b and a * b for sizes that come from files. False means the result does not fit.
inline bool add_fits(uint64_t a, uint64_t b, uint64_t& out) { return !__builtin_add_overflow(a, b, &out); }
inline bool mul_fits(uint64_t a, uint64_t b, uint64_t& out) { return !__builtin_mul_overflow(a, b, &out); }

}  // namespace vw
