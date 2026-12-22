// Arrays of numbers as bytes, through the reader and writer of base.
// Promise: get_array never allocates more memory than the bytes that are really there.
// Design: docs/CODE_RULES.md rule 8.
#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <vector>

#include "base/bytes.h"

namespace vw::index {

template <class T>
void put_array(ByteWriter& out, std::span<const T> values) {
  std::array<uint8_t, 4096> piece;
  constexpr size_t kPerPiece = piece.size() / sizeof(T);
  for (size_t at = 0; at < values.size(); at += kPerPiece) {
    const size_t size = std::min(kPerPiece, values.size() - at) * sizeof(T);
    std::memcpy(piece.data(), values.data() + at, size);
    out.put_bytes({piece.data(), size});
  }
}

// An empty array after a failure; the reader then says so.
template <class T>
std::vector<T> get_array(ByteReader& in, uint64_t count) {
  uint64_t size = 0;
  if (!mul_fits(count, sizeof(T), size)) in.fail();
  const ByteSpan bytes = in.get_bytes(size);
  std::vector<T> values(in.ok() ? static_cast<size_t>(count) : 0);
  if (!values.empty()) std::memcpy(values.data(), bytes.data(), bytes.size());
  return values;
}

}  // namespace vw::index
