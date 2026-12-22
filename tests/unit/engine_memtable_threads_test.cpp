// One thread adds and marks rows, others read at the same time. The race detector watches.
#include <algorithm>
#include <array>
#include <atomic>
#include <thread>

#include "engine_test_rows.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint32_t kIds = 12;
constexpr uint32_t kRequests = 3000;

// Request `seq` replaces the row of one id. Its content follows from the seq alone.
std::string id_at(uint64_t seq) { return "id" + std::to_string(seq * seq % kIds); }
TestRow row_at(uint64_t seq) {
  TestRow row{id_at(seq), {{1, {static_cast<float>(seq), 1}}}, {{2, "word n" + std::to_string(seq)}}, {{"seq", value(int64_t(seq))}}};
  if (seq % 5 == 0) row.vectors.clear();
  if (seq % 7 == 0) row.vectors[3] = std::vector<float>(100, static_cast<float>(seq));
  return row;
}
// By seq and id: the request that wrote the visible version, or 0. It is made before any thread
// starts. The race detector on macOS does not know how C++ protects a table inside a function.
const std::vector<std::array<uint64_t, kIds>> kWriters = [] {
  std::vector<std::array<uint64_t, kIds>> all(kRequests + 1);
  for (uint64_t s = 1; s <= kRequests; ++s) {
    all[s] = all[s - 1];
    all[s][s * s % kIds] = s;
  }
  return all;
}();
uint64_t writer_of(uint32_t i, uint64_t seq) { return kWriters[seq][i]; }

// Everything that a reader can ask, at one old seq.
bool answers_fit(const Memtable& table, uint64_t seq) {
  const uint32_t rows = table.row_count();
  const Bitmap visible = table.visible_rows(seq, rows);
  bool ok = true;
  uint32_t expected = 0;
  uint64_t best = 0;
  for (uint32_t i = 0; i < kIds; ++i) {
    const std::string id = "id" + std::to_string(i);
    const uint64_t writer = writer_of(i, seq);
    const std::optional<uint32_t> found = table.find(id, seq);
    if (found.has_value() != (writer != 0)) return false;
    if (!found) continue;
    ++expected;
    if (writer % 5 != 0) best = std::max(best, writer);
    ok = ok && visible.test(*found) && table.id(*found) == id;
    ok = ok && must(table.text(2, *found)) == "word n" + std::to_string(writer);
    ok = ok && table.vector(1, *found).empty() == (writer % 5 == 0);
    ok = ok && std::ranges::equal(table.metadata(*found), prepared(row_at(writer)).stored.metadata);
  }
  VectorQuery query;
  query.field = 1;
  const std::vector<float> one = {1, 0};
  query.vector = one;
  query.k = 1;
  const VectorAnswer answer = must(table.search_vector(query, visible));
  ok = ok && answer.hits.size() == (best == 0 ? 0U : 1U);
  if (best != 0) ok = ok && answer.hits[0].score == static_cast<float>(best);

  const auto lock = table.text_lock();
  const text::Source* words = table.text_source(2);
  uint32_t with_word = 0;
  if (words != nullptr) {
    const Bitmap now = table.visible_rows(seq, words->row_count());
    words->visit("word", [&](const text::Posting& posting) { with_word += now.test(posting.row) ? 1U : 0U; });
  }
  return ok && with_word == expected && visible.count() == expected;
}

}  // namespace

TEST_CASE("readers with old and new snapshots see their own state while rows are added and marked") {
  Memtable table(kKey);
  table.set_metric(1, Metric::kDot, 2);
  std::atomic<uint64_t> published{0};
  std::atomic<bool> all_fit{true};
  std::atomic<uint64_t> checks{0};
  std::vector<std::thread> readers;
  for (uint64_t reader = 0; reader < 3; ++reader) {
    readers.emplace_back([&, reader] {
      uint64_t old = 0;
      while (published.load() < kRequests) {
        const uint64_t now = published.load();
        if (!answers_fit(table, now) || !answers_fit(table, old)) all_fit = false;
        old = now - std::min(now, reader * 10);
        ++checks;
      }
    });
  }
  for (uint64_t seq = 1; seq <= kRequests; ++seq) {
    if (seq == kRequests / 2) table.set_metric(3, Metric::kL2, 100);  // a field that is added later
    if (seq < kRequests / 2 && seq % 7 == 0) {
      TestRow row = row_at(seq);
      row.vectors.erase(3);
      if (const auto older = table.find(row.id, seq)) table.mark(*older, seq);
      table.add(prepared(row), seq);
    } else {
      if (const auto older = table.find(id_at(seq), seq)) table.mark(*older, seq);
      table.add(prepared(row_at(seq)), seq);
    }
    published.store(seq);
    // The readers get at least one look between two requests on average, on a busy machine too.
    while (checks.load() < seq) std::this_thread::yield();
  }
  for (std::thread& reader : readers) reader.join();
  CHECK(all_fit);
  CHECK(answers_fit(table, kRequests));
}
