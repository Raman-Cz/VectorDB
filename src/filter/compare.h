// Comparison rules for single values, shared by Value and by values in stored bytes.
// Promise: numbers compare by exact value, never after rounding.
// Design: docs/API.md section 6.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

#include "base/plant.h"

namespace vw::filter {

inline int order(int64_t a, int64_t b) { return a < b ? -1 : a > b ? 1 : 0; }
inline int order(double a, double b) { return a < b ? -1 : a > b ? 1 : 0; }
inline int order(std::string_view a, std::string_view b) { return order(int64_t{a.compare(b)}, int64_t{0}); }
inline int order(int64_t a, double b) {
  if (VW_PLANT("filter.int_as_float")) return order(static_cast<double>(a), b);
  if (b >= 0x1p63) return -1;  // above every 64-bit integer, so the cast below would be undefined
  if (b < -0x1p63) return 1;
  const auto whole = static_cast<int64_t>(b);  // drops the fraction, towards zero
  if (a != whole) return a < whole ? -1 : 1;
  return order(0.0, b - static_cast<double>(whole));  // exact: `whole` came from a float
}
inline int order(double a, int64_t b) { return -order(b, a); }

template <class T>
inline constexpr bool is_number = std::is_same_v<T, int64_t> || std::is_same_v<T, double>;
template <class T>
inline constexpr bool is_text = std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view>;

// The order of two single values, or nothing if they have none.
template <class A, class B>
std::optional<int> order_of(const A& a, const B& b) {
  if constexpr ((is_number<A> && is_number<B>) || (is_text<A> && is_text<B>)) {
    return order(a, b);
  } else {
    return std::nullopt;
  }
}

// Null, true and false, numbers and strings. Lists and objects are compared by the callers.
template <class A, class B>
bool equal_single(const A& a, const B& b) {
  if constexpr (std::is_same_v<A, std::nullptr_t> && std::is_same_v<B, std::nullptr_t>) {
    return true;
  } else if constexpr (std::is_same_v<A, bool> && std::is_same_v<B, bool>) {
    return a == b;
  } else {
    return order_of(a, b) == 0;
  }
}

}  // namespace vw::filter
