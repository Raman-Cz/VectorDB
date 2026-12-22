// Speed and recall of src/index on GloVe word vectors, to compare with bench/baseline/hnswlib_glove.py.
// 100,000 rows of 50 numbers, cosine. The 1,000 queries are rows 100,000, 100,050, ... of the file,
// so no query is stored. Links: 16 for each node, build effort 200, as in the hnswlib run.
//
//   tools/build.sh release index
//   c++ -std=c++20 -O3 -Isrc bench/index/glove_bench.cpp build/release/libvw_index.a build/release/libvw_base.a -o build/glove_bench
//   build/glove_bench <glove file> [threads for the parallel build]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "index/index.h"

using namespace vw;
using index::CodeSet;
using index::Graph;
using index::Metric;
using index::SearchOptions;
using index::SearchResult;
using index::VectorSet;

namespace {

constexpr uint32_t kRows = 100'000;
constexpr uint32_t kQueries = 1'000;
constexpr uint32_t kDim = 50;

double seconds(const std::function<void()>& work) {
  const auto start = std::chrono::steady_clock::now();
  work();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// The middle of three runs, because other programs use the machine too.
double middle_of_three(const std::function<void()>& work) {
  double runs[3];
  for (double& run : runs) run = seconds(work);
  std::sort(runs, runs + 3);
  return runs[1];
}

struct Glove {
  std::vector<float> rows;
  std::vector<std::vector<float>> queries;
};

Glove load(const char* path) {
  Glove glove;
  std::ifstream file(path);
  std::string line;
  for (uint32_t i = 0; i < kRows + 50 * kQueries && std::getline(file, line); ++i) {
    if (i >= kRows && i % 50 != 0) continue;
    std::vector<float> v;
    const char* at = line.c_str() + line.find(' ');
    for (uint32_t d = 0; d < kDim; ++d) {
      char* end = nullptr;
      v.push_back(std::strtof(at, &end));
      at = end;
    }
    const std::vector<float> unit = index::prepare_vector(v, kDim, Metric::kCosine).value();
    if (i < kRows) {
      glove.rows.insert(glove.rows.end(), unit.begin(), unit.end());
    } else {
      glove.queries.push_back(unit);
    }
  }
  return glove;
}

using Answers = std::vector<SearchResult>;

Answers scan_all(const VectorSet& rows, const CodeSet* codes, const Glove& glove) {
  Answers answers;
  for (const std::vector<float>& query : glove.queries) answers.push_back(index::scan(rows, codes, query, {}).value());
  return answers;
}

void report_scan(const char* name, const VectorSet& rows, const CodeSet* codes, const Glove& glove) {
  Answers answers;
  const double time = middle_of_three([&] { answers = scan_all(rows, codes, glove); });
  double checks = 0;
  for (const SearchResult& answer : answers) checks += static_cast<double>(answer.full_checks);
  std::printf("scan %-13s %.3f ms per query, %.0f full comparisons\n", name, 1000 * time / kQueries, checks / kQueries);
}

// A returned row counts as correct if its score reaches the 10th best score.
double recall(const Answers& answers, const Answers& truth) {
  double correct = 0;
  for (size_t i = 0; i < answers.size(); ++i) {
    for (const index::Hit& hit : answers[i].hits) correct += hit.score >= truth[i].hits.back().score ? 1 : 0;
  }
  return correct / (10.0 * kQueries);
}

Graph build(const VectorSet& rows, const CodeSet& codes, unsigned threads) {
  ThreadPool pool(threads - 1);  // the calling thread works too
  std::vector<Graph> graph;
  const double time = seconds([&] { graph.push_back(Graph::build(rows, codes, {}, pool).value()); });
  std::printf("graph, %u threads: %.1f s, own check: recall %.4f, %u extra starts, %.1f MB\n", threads, time,
              static_cast<double>(graph[0].checked_recall()), graph[0].extra_starts(),
              static_cast<double>(graph[0].memory_bytes()) / 1e6);
  return std::move(graph[0]);
}

void report_graph(const Graph& graph, const VectorSet& rows, const CodeSet& codes, const Glove& glove,
                  const Answers& truth) {
  for (const uint32_t effort : {20U, 40U, 80U, 160U, 320U}) {
    Answers answers;
    const double time = middle_of_three([&] {
      answers.clear();
      for (const std::vector<float>& query : glove.queries) {
        answers.push_back(index::search_graph(graph, rows, codes, query, effort, ~uint64_t{0}, {}).value());
      }
    });
    double visited = 0;
    for (const SearchResult& answer : answers) visited += static_cast<double>(answer.visited);
    std::printf("effort %3u  recall@10 %.4f  %6.0f queries per second  %5.0f rows visited\n", effort,
                recall(answers, truth), kQueries / time, visited / kQueries);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: glove_bench <glove.6B.50d.txt> [threads]\n");
    return 1;
  }
  const Glove glove = load(argv[1]);
  if (glove.queries.size() != kQueries) {
    std::fprintf(stderr, "the file has too few rows\n");
    return 1;
  }
  const VectorSet rows{glove.rows.data(), kRows, kDim, Metric::kCosine};
  ThreadPool alone(0);
  CodeSet codes;
  std::printf("codes, 1 thread: %.3f s\n", seconds([&] { codes = CodeSet::build(rows, alone); }));
  report_scan("without codes", rows, nullptr, glove);
  report_scan("with codes", rows, &codes, glove);
  const Answers truth = scan_all(rows, nullptr, glove);
  const Graph graph = build(rows, codes, 1);
  report_graph(graph, rows, codes, glove, truth);
  const unsigned threads = argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 4;
  if (threads > 1) report_graph(build(rows, codes, threads), rows, codes, glove, truth);
}
