// The lower line for the comparison: hnswlib with NEON distance code, only the graph, in memory.
// It has no disk, no filter, no ids and no Python. A database cannot be much faster than this with
// the same kind of graph. The NEON code is the one of bench/baseline/hnswlib_neon.cpp, because
// hnswlib has fast distance code for Intel processors only.
//
//   c++ -std=c++17 -O3 -I<folder of hnswlib 0.8.0> bench/compare/hnswlib_search.cpp -o hnswlib_search
//   hnswlib_search <rows> <queries> <found> <numbers in a vector> <seconds> <ef>...
//
// Rows and queries are 32-bit numbers without a header, with length 1. <found> gets the row numbers
// for each ef and query, as 32-bit integers. bench/compare/run.py computes the recall from them,
// with the same function as for each product. Links and build effort are those of vecwell: 16, 200.
#include <arm_neon.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "hnswlib/hnswlib.h"

constexpr size_t kTop = 10, kLinks = 16, kBuildEffort = 200, kBuildThreads = 4;

float neon_distance(const void* a_raw, const void* b_raw, const void* dim_raw) {
  const auto* a = static_cast<const float*>(a_raw);
  const auto* b = static_cast<const float*>(b_raw);
  const size_t dim = *static_cast<const size_t*>(dim_raw);
  float32x4_t s0 = vdupq_n_f32(0), s1 = s0, s2 = s0, s3 = s0;
  size_t i = 0;
  for (; i + 16 <= dim; i += 16) {
    s0 = vfmaq_f32(s0, vld1q_f32(a + i), vld1q_f32(b + i));
    s1 = vfmaq_f32(s1, vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    s2 = vfmaq_f32(s2, vld1q_f32(a + i + 8), vld1q_f32(b + i + 8));
    s3 = vfmaq_f32(s3, vld1q_f32(a + i + 12), vld1q_f32(b + i + 12));
  }
  float sum = vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3)));
  for (; i < dim; ++i) sum += a[i] * b[i];
  return 1.0F - sum;
}

struct NeonSpace : hnswlib::SpaceInterface<float> {
  size_t dim;
  explicit NeonSpace(size_t the_dim) : dim(the_dim) {}
  size_t get_data_size() override { return dim * sizeof(float); }
  hnswlib::DISTFUNC<float> get_dist_func() override { return neon_distance; }
  void* get_dist_func_param() override { return &dim; }
};

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::vector<float> read_numbers(const char* path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) {
    std::fprintf(stderr, "cannot read %s\n", path);
    std::exit(1);
  }
  std::vector<float> numbers(size_t(file.tellg()) / sizeof(float));
  file.seekg(0);
  file.read(reinterpret_cast<char*>(numbers.data()), std::streamsize(numbers.size() * sizeof(float)));
  return numbers;
}

template <class Work>
void in_threads(size_t threads, const Work& work) {
  std::vector<std::thread> running;
  for (size_t t = 0; t < threads; ++t) running.emplace_back(work, t);
  for (std::thread& thread : running) thread.join();
}

int main(int argc, char** argv) {
  if (argc < 7) return 1;
  const std::vector<float> rows = read_numbers(argv[1]), queries = read_numbers(argv[2]);
  const size_t dim = std::strtoul(argv[4], nullptr, 10);
  const double seconds = std::strtod(argv[5], nullptr);
  const size_t row_count = rows.size() / dim, query_count = queries.size() / dim;
  NeonSpace space(dim);
  hnswlib::HierarchicalNSW<float> index(&space, row_count, kLinks, kBuildEffort, 42);
  double start = now();
  index.addPoint(&rows[0], 0);
  std::atomic<size_t> next{1};
  in_threads(kBuildThreads, [&](size_t) {
    for (size_t r = next++; r < row_count; r = next++) index.addPoint(&rows[r * dim], r);
  });
  std::printf("{\"build_s\": %.3f, \"threads\": %zu, \"rows\": %zu}\n", now() - start, kBuildThreads, row_count);

  std::ofstream found_file(argv[3], std::ios::binary);
  for (int a = 6; a < argc; ++a) {
    index.setEf(std::max(kTop, size_t(std::strtoul(argv[a], nullptr, 10))));
    std::vector<int> found(query_count * kTop, -1);
    for (size_t clients : {size_t(1), size_t(8)}) {
      std::vector<double> rates(clients);
      in_threads(clients, [&](size_t client) {
        size_t asked = 0;
        const double begin = now();
        double passed = 0;
        // At least all queries of this client once, and at least the wanted time.
        for (size_t q = client; passed < seconds || asked < query_count / clients + 1; q = q + clients < query_count ? q + clients : client) {
          auto best = index.searchKnn(&queries[q * dim], kTop);
          for (size_t place = best.size(); place-- > 0; best.pop()) found[q * kTop + place] = int(best.top().second);
          ++asked;
          passed = now() - begin;
        }
        rates[client] = double(asked) / passed;
      });
      double rate = 0;
      for (double r : rates) rate += r;
      std::printf("{\"clients\": %zu, \"effort\": {\"ef\": %s}, \"rate\": %.1f}\n", clients, argv[a], rate);
    }
    found_file.write(reinterpret_cast<const char*>(found.data()), std::streamsize(found.size() * sizeof(int)));
  }
}
