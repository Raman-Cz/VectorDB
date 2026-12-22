// hnswlib on the same data and queries as bench/index/glove_bench.cpp, once with its own distance
// code and once with NEON code. hnswlib has fast distance code for Intel processors only, so a
// comparison on an ARM machine with its own code is not fair to it.
//
//   c++ -std=c++17 -O3 -I<folder of the hnswlib repository> bench/baseline/hnswlib_neon.cpp -o build/hnswlib_neon
//   build/hnswlib_neon <glove file>
#include <arm_neon.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "hnswlib/hnswlib.h"

constexpr size_t kRows = 100'000, kQueries = 1'000, kDim = 50, kTop = 10;

float neon_distance(const void* a_raw, const void* b_raw, const void*) {
  const auto* a = static_cast<const float*>(a_raw);
  const auto* b = static_cast<const float*>(b_raw);
  float32x4_t s0 = vdupq_n_f32(0), s1 = s0, s2 = s0, s3 = s0;
  size_t i = 0;
  for (; i + 16 <= kDim; i += 16) {
    s0 = vfmaq_f32(s0, vld1q_f32(a + i), vld1q_f32(b + i));
    s1 = vfmaq_f32(s1, vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    s2 = vfmaq_f32(s2, vld1q_f32(a + i + 8), vld1q_f32(b + i + 8));
    s3 = vfmaq_f32(s3, vld1q_f32(a + i + 12), vld1q_f32(b + i + 12));
  }
  float sum = vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3)));
  for (; i < kDim; ++i) sum += a[i] * b[i];
  return 1.0F - sum;
}

struct NeonSpace : hnswlib::SpaceInterface<float> {
  size_t dim = kDim;
  size_t get_data_size() override { return kDim * sizeof(float); }
  hnswlib::DISTFUNC<float> get_dist_func() override { return neon_distance; }
  void* get_dist_func_param() override { return &dim; }
};

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

int main(int argc, char** argv) {
  if (argc < 2) return 1;
  std::ifstream file(argv[1]);
  std::string line;
  std::vector<float> rows, queries;
  for (size_t i = 0; i < kRows + 50 * kQueries && std::getline(file, line); ++i) {
    if (i >= kRows && i % 50 != 0) continue;
    float v[kDim];
    const char* at = line.c_str() + line.find(' ');
    double squares = 0;
    for (float& x : v) {
      char* end = nullptr;
      x = std::strtof(at, &end);
      at = end;
      squares += double(x) * x;
    }
    for (float x : v) (i < kRows ? rows : queries).push_back(float(x / std::sqrt(squares)));
  }
  std::vector<std::set<size_t>> truth(kQueries);
  for (size_t q = 0; q < kQueries; ++q) {
    std::vector<std::pair<float, size_t>> all(kRows);
    for (size_t r = 0; r < kRows; ++r) all[r] = {neon_distance(&queries[q * kDim], &rows[r * kDim], nullptr), r};
    std::partial_sort(all.begin(), all.begin() + kTop, all.end());
    for (size_t k = 0; k < kTop; ++k) truth[q].insert(all[k].second);
  }
  hnswlib::InnerProductSpace plain(kDim);
  NeonSpace neon;
  for (hnswlib::SpaceInterface<float>* space : {static_cast<hnswlib::SpaceInterface<float>*>(&plain), static_cast<hnswlib::SpaceInterface<float>*>(&neon)}) {
    hnswlib::HierarchicalNSW<float> index(space, kRows, 16, 200, 42);
    double t = now();
    for (size_t r = 0; r < kRows; ++r) index.addPoint(&rows[r * kDim], r);
    std::printf("%s distance code: build with 1 thread %.1f s\n", space == &plain ? "hnswlib's own" : "NEON", now() - t);
    for (size_t effort : {20, 40, 80, 160, 320}) {
      index.setEf(effort);
      double times[3], correct = 0;
      for (double& time : times) {
        correct = 0;
        t = now();
        for (size_t q = 0; q < kQueries; ++q) {
          auto found = index.searchKnn(&queries[q * kDim], kTop);
          for (; !found.empty(); found.pop()) correct += truth[q].count(found.top().second);
        }
        time = now() - t;
      }
      std::sort(times, times + 3);
      std::printf("  effort %3zu  recall@10 %.4f  %6.0f queries per second\n", effort, correct / (kTop * kQueries), kQueries / times[1]);
    }
  }
}
