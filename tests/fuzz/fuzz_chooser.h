// Turns the bytes of an input into choices, values and filters.
// Promise: every input gives something, and the same input always gives the same. When the bytes
// end, every choice is 0, so every loop that asks more() ends.
#pragma once

#include <array>
#include <limits>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/utf8.h"
#include "filter/filter.h"

namespace vw::fuzz {

class Chooser {
 public:
  explicit Chooser(ByteSpan bytes) : in_(bytes) {}
  bool more() const { return in_.remaining() > 0; }

  template <class T>
  T raw() {
    if (in_.remaining() < sizeof(T)) return T{};
    return in_.get<T>();
  }
  size_t pick(size_t bound) { return raw<uint8_t>() % bound; }  // bound: at most 256
  bool one_in(size_t bound) { return more() && pick(bound) == bound - 1; }
  template <class T, size_t kCount>
  T any_of(const std::array<T, kCount>& items) {
    return items[pick(kCount)];
  }

  int64_t integer() {
    using Limits = std::numeric_limits<int64_t>;
    constexpr int64_t kTwo53 = int64_t{1} << 53;  // from here on, a float cannot hold every integer
    constexpr std::array<int64_t, 12> kNumbers = {0, 1, 2, -1, 7, kTwo53 - 1, kTwo53, kTwo53 + 1, -kTwo53 - 1,
                                                  Limits::max(), Limits::min(), Limits::max() - 511};
    const size_t choice = pick(kNumbers.size() + 1);
    return choice < kNumbers.size() ? kNumbers[choice] : raw<int64_t>();
  }
  double floating() {
    using Limits = std::numeric_limits<double>;
    constexpr std::array<double, 14> kNumbers = {0.0, 1.0, -0.0, 0.5, 7.0, -1.0, 0x1p53, 0x1p53 + 2, 0x1p63, -0x1p63,
                                                 Limits::max(), Limits::denorm_min(), Limits::infinity(), Limits::quiet_NaN()};
    const size_t choice = pick(kNumbers.size() + 1);
    return choice < kNumbers.size() ? kNumbers[choice] : raw<double>();
  }
  // Mostly short and from a small set, so that two of them are often equal.
  std::string text() {
    static const std::array<std::string, 10> kTexts = {
        "a", "", "b", "ab", "tenant", "year", "price", "\xC3\xA9", std::string("a\0b", 3), "\xF0\x9F\x98\x80"};
    const size_t choice = pick(kTexts.size() + 2);
    if (choice < kTexts.size()) return kTexts[choice];
    std::string raw_text(as_text(in_.get_bytes(std::min<uint64_t>(pick(40), in_.remaining()))));
    // Half of the raw texts may be bad UTF-8.
    return choice == kTexts.size() && !valid_utf8(raw_text) ? "bad" : raw_text;
  }

  filter::Value value(uint32_t depth = 0) {
    filter::Value out;
    switch (pick(depth < 20 ? 8 : 5)) {
      case 0: out.data = integer(); break;
      case 1: out.data = text(); break;
      case 2: out.data = floating(); break;
      case 3: out.data = one_in(2); break;
      case 4: out.data = nullptr; break;
      case 5:
      case 6: {
        filter::List list;
        for (size_t left = pick(5); left > 0; --left) list.push_back(value(depth + 1));
        out.data = std::move(list);
        break;
      }
      default: out.data = object(depth + 1); break;
    }
    return out;
  }
  filter::Object object(uint32_t depth = 0) {
    filter::Object out;
    for (size_t left = pick(5); left > 0; --left) {
      const std::string key = text();  // before value(): the order of the choices must be fixed
      out[key] = value(depth);
    }
    return out;
  }
  // For a declared field: mostly a value that it accepts.
  filter::Value value_of(filter::FieldType type) {
    if (one_in(8)) return {nullptr};
    if (one_in(32)) return value();
    if (type == filter::FieldType::kString) return {text()};
    if (type == filter::FieldType::kBool) return {one_in(2)};
    if (type == filter::FieldType::kInt || one_in(3)) return {integer()};
    return {floating()};
  }
  // Can break every rule of check_filter().
  filter::Filter filter(uint32_t depth = 0) {
    filter::Filter out;
    out.op = static_cast<filter::Op>(pick(12));
    if (out.op >= filter::Op::kAnd) {
      const size_t children = depth > 20 ? 0 : (out.op == filter::Op::kNot && !one_in(16) ? 1 : pick(4));
      for (size_t i = 0; i < children; ++i) out.children.push_back(filter(depth + 1));
      if (one_in(32)) out.values.push_back(value());
      return out;
    }
    out.field = text();
    const size_t values = out.op == filter::Op::kIn ? pick(5) : (out.op == filter::Op::kExists ? 0 : 1);
    for (size_t i = 0; i < values; ++i) out.values.push_back(value(one_in(4) ? 0 : 20));
    if (one_in(32)) out.values.push_back(value());
    return out;
  }

 private:
  ByteReader in_;
};

}  // namespace vw::fuzz
