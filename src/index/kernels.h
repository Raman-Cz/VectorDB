// Distance kernels: the innermost loops of every vector search.
// Promise: a kernel gives the same result for the same input on every call, so two paths that
// rank with full vectors agree to the last bit. rounding_factor() bounds the error of each one.
// Design: docs/DESIGN.md section 9.
//
// The NEON version is chosen when the code is compiled. The portable version gives equal integer
// results, and float results within the same rounding bound.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define VW_INDEX_NEON 1
#endif

namespace vw::index {

// Rounding error of the float kernels.
//
// u = 2^-24 is the error of one float operation. In each kernel a product meets at most n + 8
// additions: the longest chain of one accumulator, 3 steps that join accumulators, 2 that join
// the lanes, and the tail. The l2 kernel adds one subtraction, whose error counts twice because the
// difference is squared. So n + 16 operations cover both kernels, with 6 to spare for the 64-bit
// arithmetic of the callers. The usual bound (Higham, "Accuracy and Stability", section 3.1) is
//   |computed - true| <= g * sum |a_i * b_i|,   g = m*u / (1 - m*u),   m = n + 16.
// For n up to 131,072, m*u is below 0.0079, so 1.01 * m * u is at least g.
inline double rounding_factor(size_t n) { return 1.01 * static_cast<double>(n + 16) * 0x1p-24; }

// Products below the smallest float lose at most 2^-150 each. Additions of tiny floats are exact.
inline double underflow_error(size_t n) { return static_cast<double>(n + 16) * 0x1p-149; }

// The sum of the squares in 64-bit. It is finite exactly if every number is finite. Eight sums side
// by side let the compiler use its vector instructions.
inline double sum_of_squares(const float* a, size_t n) {
  double sums[8] = {};
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    for (size_t j = 0; j < 8; ++j) sums[j] += static_cast<double>(a[i + j]) * static_cast<double>(a[i + j]);
  }
  for (; i < n; ++i) sums[0] += static_cast<double>(a[i]) * static_cast<double>(a[i]);
  double sum = 0;
  for (const double part : sums) sum += part;
  return sum;
}

namespace portable {

inline float dot(const float* a, const float* b, size_t n) {
  float sum = 0;
  for (size_t i = 0; i < n; ++i) sum += a[i] * b[i];
  return sum;
}

inline float squared_distance(const float* a, const float* b, size_t n) {
  float sum = 0;
  for (size_t i = 0; i < n; ++i) {
    const float d = a[i] - b[i];
    sum += d * d;
  }
  return sum;
}

// Fits in 32 bits for up to 131,071 numbers.
inline int32_t dot(const int8_t* a, const int8_t* b, size_t n) {
  int32_t sum = 0;
  for (size_t i = 0; i < n; ++i) sum += static_cast<int32_t>(a[i]) * static_cast<int32_t>(b[i]);
  return sum;
}

}  // namespace portable

#if defined(VW_INDEX_NEON)

inline float dot(const float* a, const float* b, size_t n) {
  float32x4_t s0 = vdupq_n_f32(0);
  float32x4_t s1 = s0;
  float32x4_t s2 = s0;
  float32x4_t s3 = s0;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    s0 = vfmaq_f32(s0, vld1q_f32(a + i), vld1q_f32(b + i));
    s1 = vfmaq_f32(s1, vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    s2 = vfmaq_f32(s2, vld1q_f32(a + i + 8), vld1q_f32(b + i + 8));
    s3 = vfmaq_f32(s3, vld1q_f32(a + i + 12), vld1q_f32(b + i + 12));
  }
  for (; i + 4 <= n; i += 4) s0 = vfmaq_f32(s0, vld1q_f32(a + i), vld1q_f32(b + i));
  float sum = vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3)));
  for (; i < n; ++i) sum += a[i] * b[i];
  return sum;
}

inline float squared_distance(const float* a, const float* b, size_t n) {
  float32x4_t s0 = vdupq_n_f32(0);
  float32x4_t s1 = s0;
  float32x4_t s2 = s0;
  float32x4_t s3 = s0;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    const float32x4_t d0 = vsubq_f32(vld1q_f32(a + i), vld1q_f32(b + i));
    const float32x4_t d1 = vsubq_f32(vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    const float32x4_t d2 = vsubq_f32(vld1q_f32(a + i + 8), vld1q_f32(b + i + 8));
    const float32x4_t d3 = vsubq_f32(vld1q_f32(a + i + 12), vld1q_f32(b + i + 12));
    s0 = vfmaq_f32(s0, d0, d0);
    s1 = vfmaq_f32(s1, d1, d1);
    s2 = vfmaq_f32(s2, d2, d2);
    s3 = vfmaq_f32(s3, d3, d3);
  }
  for (; i + 4 <= n; i += 4) {
    const float32x4_t d = vsubq_f32(vld1q_f32(a + i), vld1q_f32(b + i));
    s0 = vfmaq_f32(s0, d, d);
  }
  float sum = vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3)));
  for (; i < n; ++i) {
    const float d = a[i] - b[i];
    sum += d * d;
  }
  return sum;
}

// sum + the products of 16 pairs of codes.
inline int32x4_t add_products(int32x4_t sum, int8x16_t a, int8x16_t b) {
#if defined(__ARM_FEATURE_DOTPROD)
  return vdotq_s32(sum, a, b);
#else
  const int16x8_t low = vmull_s8(vget_low_s8(a), vget_low_s8(b));
  return vpadalq_s16(vpadalq_s16(sum, low), vmull_high_s8(a, b));
#endif
}

inline int32_t dot(const int8_t* a, const int8_t* b, size_t n) {
  int32x4_t s0 = vdupq_n_s32(0);
  int32x4_t s1 = s0;
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    s0 = add_products(s0, vld1q_s8(a + i), vld1q_s8(b + i));
    s1 = add_products(s1, vld1q_s8(a + i + 16), vld1q_s8(b + i + 16));
  }
  for (; i + 16 <= n; i += 16) s0 = add_products(s0, vld1q_s8(a + i), vld1q_s8(b + i));
  int32_t sum = vaddvq_s32(vaddq_s32(s0, s1));
  for (; i < n; ++i) sum += static_cast<int32_t>(a[i]) * static_cast<int32_t>(b[i]);
  return sum;
}

#else

using portable::dot;
using portable::squared_distance;

#endif

}  // namespace vw::index
