// Measures how long an exact scan takes on this machine, for float32 and int8 vectors.
// The planner needs this number: below some match count, an exact scan beats the graph index.
// Each scan keeps the best 10 results, as a real query does. One thread.
#include <algorithm>
#include <arm_neon.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <queue>
#include <random>
#include <vector>

static float dot_f32(const float* a, const float* b, size_t n) {
  float32x4_t s0 = vdupq_n_f32(0), s1 = s0, s2 = s0, s3 = s0;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    s0 = vfmaq_f32(s0, vld1q_f32(a + i), vld1q_f32(b + i));
    s1 = vfmaq_f32(s1, vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    s2 = vfmaq_f32(s2, vld1q_f32(a + i + 8), vld1q_f32(b + i + 8));
    s3 = vfmaq_f32(s3, vld1q_f32(a + i + 12), vld1q_f32(b + i + 12));
  }
  float r = vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3)));
  for (; i < n; ++i) r += a[i] * b[i];
  return r;
}

static int32_t dot_i8(const int8_t* a, const int8_t* b, size_t n) {
  int32x4_t s0 = vdupq_n_s32(0), s1 = s0;
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    s0 = vdotq_s32(s0, vld1q_s8(a + i), vld1q_s8(b + i));
    s1 = vdotq_s32(s1, vld1q_s8(a + i + 16), vld1q_s8(b + i + 16));
  }
  int32_t r = vaddvq_s32(vaddq_s32(s0, s1));
  for (; i < n; ++i) r += int32_t(a[i]) * b[i];
  return r;
}

template <class T, class F>
static double scan_ms(const std::vector<T>& data, const std::vector<uint32_t>& ids, size_t dim, F dot) {
  std::vector<double> times;
  volatile float sink = 0;
  for (int rep = 0; rep < 9; ++rep) {
    const T* q = data.data() + size_t(rep) * dim;
    auto t0 = std::chrono::steady_clock::now();
    std::priority_queue<std::pair<float, uint32_t>, std::vector<std::pair<float, uint32_t>>, std::greater<>> top;
    for (uint32_t id : ids) {
      float d = float(dot(q, data.data() + size_t(id) * dim, dim));
      if (top.size() < 10) top.emplace(d, id);
      else if (d > top.top().first) { top.pop(); top.emplace(d, id); }
    }
    sink = sink + top.top().first;
    times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  }
  std::sort(times.begin(), times.end());
  return times[times.size() / 2];
}

int main() {
  const size_t total = 200000;
  std::mt19937 rng(7);
  std::printf("dim   matches  order       float32_ms  int8_ms\n");
  for (size_t dim : {384, 768, 1536}) {
    std::vector<float> f(total * dim);
    std::vector<int8_t> b(total * dim);
    for (size_t i = 0; i < f.size(); ++i) { int v = int(rng() % 255) - 127; f[i] = float(v) / 127.f; b[i] = int8_t(v); }
    std::vector<uint32_t> all(total);
    for (size_t i = 0; i < total; ++i) all[i] = uint32_t(i);
    std::vector<uint32_t> mixed = all;
    std::shuffle(mixed.begin(), mixed.end(), rng);
    for (size_t m : {1000, 10000, 40000, 100000, 200000}) {
      std::vector<uint32_t> run(all.begin(), all.begin() + long(m));
      std::vector<uint32_t> scattered(mixed.begin(), mixed.begin() + long(m));
      std::sort(scattered.begin(), scattered.end());  // a filter gives sorted, spread-out ids
      std::printf("%-5zu %-8zu in a row    %9.2f %9.2f\n", dim, m, scan_ms(f, run, dim, dot_f32), scan_ms(b, run, dim, dot_i8));
      std::printf("%-5zu %-8zu scattered   %9.2f %9.2f\n", dim, m, scan_ms(f, scattered, dim, dot_f32), scan_ms(b, scattered, dim, dot_i8));
    }
  }
}
