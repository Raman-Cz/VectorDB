// A database on a simulated disk, and everything that a user can see of it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/check.h"
#include "engine/database.h"
#include "fs/sim_fs.h"

namespace vw::fuzz {

struct Machine {
  SimFs disk{1};
  SimClock clock;
  SimRandom random{1};
  Env env{disk, clock, random};
};

// No threads, and small limits, so that a few rows start a flush.
inline Options manual_options() {
  Options options;
  options.manual = true;
  options.min_free_disk = 0;
  options.min_free_for_deletes = 0;
  options.memory_budget = uint64_t{64} << 20;
  options.max_segment_rows = 16;
  return options;
}

// Stops the target if the call gave another answer than this code, and prints the answer.
inline void expect(const Status& status, Code code) {
  if (status.code() == code) return;
  std::fprintf(stderr, "expected %d, got: %s\n", static_cast<int>(code), status.to_string().c_str());
  VW_CHECK(status.code() == code);
}

inline bool same_values(const filter::Object& a, const filter::Object& b) {
  ByteWriter one;
  ByteWriter two;
  filter::write_object(one, a);  // 1 and 1.0 are stored apart, and a user gets back what he stored
  filter::write_object(two, b);
  return std::ranges::equal(one.span(), two.span());
}
inline bool same_row(const Row& a, const Row& b) {
  return a.id == b.id && a.vectors == b.vectors && a.texts == b.texts && same_values(a.metadata, b.metadata);
}

using Rows = std::map<std::string, Row>;
using Contents = std::map<std::string, Rows>;  // collection -> its rows

inline bool same_contents(const Contents& a, const Contents& b) {
  return std::ranges::equal(a, b, [](const auto& one, const auto& two) {
    return one.first == two.first && std::ranges::equal(one.second, two.second, [](const auto& x, const auto& y) {
      return same_row(x.second, y.second);
    });
  });
}

// The hits are rows of `rows`, each once, best first, and equal scores by id.
inline void check_hits(const SearchResponse& found, const Rows& rows, uint32_t k) {
  VW_CHECK(found.hits.size() <= k && found.expected <= k);
  if (!found.stopped_early) VW_CHECK(found.hits.size() <= found.expected);
  if (found.exact) VW_CHECK(found.hits.size() == found.expected);
  std::map<std::string, int> seen;
  for (size_t i = 0; i < found.hits.size(); ++i) {
    const SearchHit& hit = found.hits[i];
    VW_CHECK(rows.contains(hit.row.id) && ++seen[hit.row.id] == 1 && std::isfinite(hit.score));
    if (i == 0) continue;
    const SearchHit& before = found.hits[i - 1];
    VW_CHECK(before.score > hit.score || (before.score == hit.score && before.row.id < hit.row.id));
  }
}

// Asks both kinds of search for every field.
inline void search_all(const Database& database, const CollectionStats& stats, const Rows& rows) {
  const std::string& name = stats.spec.name;
  for (const VectorFieldSpec& field : stats.spec.vectors) {
    SearchRequest request;
    request.vector = std::vector<float>(field.dim, 0.5F);
    request.vector_field = field.name;
    request.k = 1000;
    const auto found = database.search(name, request);
    VW_CHECK(found.ok());
    check_hits(found.value(), rows, request.k);
    const auto with_vector = std::ranges::count_if(rows, [&](const auto& row) { return row.second.vectors.contains(field.name); });
    VW_CHECK(stats.rows_with_vector.at(field.name) == static_cast<uint64_t>(with_vector));
    VW_CHECK(found->expected == std::min<uint64_t>(static_cast<uint64_t>(with_vector), request.k));
    VW_CHECK(found->rows_without_vector == rows.size() - static_cast<uint64_t>(with_vector));
  }
  if (stats.spec.texts.empty()) return;
  SearchRequest request;
  request.text = "red blue a";
  const auto found = database.search(name, request);
  VW_CHECK(found.ok());
  check_hits(found.value(), rows, request.k);
}

// A vector that a user reads has the dimension of its field. Under cosine it has the length 1.
inline void check_vectors(const CollectionSpec& spec, const Row& row) {
  for (const auto& [name, vector] : row.vectors) {
    const auto field = std::ranges::find(spec.vectors, name, &VectorFieldSpec::name);
    VW_CHECK(field != spec.vectors.end() && vector.size() == field->dim);
    double squares = 0;
    for (const float number : vector) squares += static_cast<double>(number) * static_cast<double>(number);
    VW_CHECK(std::isfinite(squares) && (field->metric != index::Metric::kCosine || std::abs(squares - 1) < 1e-3));
  }
}

// Reads every row in pages, and compares the pages with get, stats and the searches.
inline Contents read_everything(const Database& database, uint32_t page) {
  Contents contents;
  constexpr Include kAll{true, true, true};
  const Stats stats = database.stats();
  for (const auto& [name, collection] : stats.collections) {
    Rows& rows = contents[name];
    std::vector<std::string> ids;
    ListRequest request;
    request.limit = page;
    request.include = kAll;
    while (true) {
      auto list = database.list(name, request);
      VW_CHECK(list.ok() && list->total == collection.rows && list->rows.size() <= page);
      for (Row& row : list->rows) {
        VW_CHECK(ids.empty() || ids.back() < row.id);
        ids.push_back(row.id);
        check_vectors(collection.spec, row);
        rows[row.id] = std::move(row);
      }
      if (!list->next) break;
      VW_CHECK(!list->rows.empty() && *list->next == ids.back());
      request.after = *list->next;
    }
    VW_CHECK(rows.size() == collection.rows);
    if (ids.size() <= 10'000) {
      const auto got = database.get(name, ids, kAll);
      VW_CHECK(got.ok() && got->missing.empty() && got->rows.size() == ids.size());
      for (const Row& row : got->rows) VW_CHECK(same_row(row, rows.at(row.id)));
    }
    search_all(database, collection, rows);
  }
  return contents;
}

}  // namespace vw::fuzz
