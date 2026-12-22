// The search against a second search that has no index and no segments. An independent reviewer wrote
// it from docs/DESIGN.md section 10 and text.h, before he read any .cpp file. Keep it independent.
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <thread>

#include "test_util.h"
#include "text/text.h"

namespace {

using namespace vw;
using namespace vw::text;
using Words = std::vector<std::string>;
using Rng = std::mt19937_64;
const HashKey kKey = {1, 2, 3};
size_t pick(Rng& r, size_t n) { return static_cast<size_t>(r() % n); }

struct Row {
  Counted text;
  bool visible;
  bool allowed;
};

// ---- the reference search: one list of rows, no segments, no index -------------------------------

double ref_score(const std::vector<Row>& rows, const Totals& totals, const Words& query, size_t row) {
  const double average = totals.rows == 0 ? 0 : static_cast<double>(totals.words) / static_cast<double>(totals.rows);
  double score = 0;
  std::set<std::string> done;
  for (const auto& word : query) {
    if (!done.insert(word).second) continue;
    double n = 0, count = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      if (!rows[i].visible) continue;
      for (const auto& w : rows[i].text.words) {
        if (w.word != word) continue;
        ++n;
        if (i == row) count = w.count;
      }
    }
    if (count == 0) continue;
    const double idf = std::log(1 + (static_cast<double>(totals.rows) - n + 0.5) / (n + 0.5));
    const double length = rows[row].text.length;
    score += idf * count * 2.2 / (count + 1.2 * (1 - 0.75 + 0.75 * length / average));
  }
  return score;
}

struct Split {
  std::vector<std::unique_ptr<Source>> sources;
  std::vector<Part> parts;
  std::vector<uint32_t> first;  // the global number of row 0 of each part
};
Split split(const std::vector<Row>& rows, const std::vector<uint32_t>& cuts, Rng& r) {
  Split out;
  uint32_t from = 0;
  for (size_t p = 0; p <= cuts.size(); ++p) {
    const auto to = p == cuts.size() ? static_cast<uint32_t>(rows.size()) : cuts[p];
    std::vector<Counted> texts;
    Bitmap visible(to - from), allowed(to - from);
    for (uint32_t i = from; i < to; ++i) {
      texts.push_back(rows[i].text);
      if (rows[i].visible) visible.set(i - from);
      if (rows[i].allowed) allowed.set(i - from);
    }
    if (pick(r, 2) == 0) {
      auto growing = std::make_unique<GrowingText>(kKey);
      for (const auto& t : texts) growing->add_row(t);
      out.sources.push_back(std::move(growing));
    } else {
      ByteWriter bytes;
      SealedText::build(texts, kKey).write(bytes);
      const Bytes stored = bytes.take();
      out.sources.push_back(std::make_unique<SealedText>(test::must(SealedText::read(stored, to - from))));
    }
    out.parts.push_back({out.sources.back().get(), std::move(visible), std::move(allowed)});
    out.first.push_back(from);
    from = to;
  }
  return out;
}
Totals totals_of(const std::vector<Row>& rows) {
  Totals t;
  for (const auto& row : rows) {
    if (!row.visible || row.text.length == 0) continue;
    ++t.rows;
    t.words += row.text.length;
  }
  return t;
}
const auto kGoOn = [] { return false; };

}  // namespace

TEST_CASE("review: the search gives the scores of the reference for every split") {
  Rng r(test::seed_or(31));
  size_t hits_seen = 0, ties_seen = 0;
  for (int round = 0; round < 400; ++round) {
    std::vector<Row> rows;
    const size_t n = pick(r, 50);
    for (size_t i = 0; i < n; ++i) {
      std::string text;
      for (size_t w = pick(r, 12); w > 0; --w) text += "w" + std::to_string(pick(r, 6)) + " ";
      rows.push_back({count_words(text), pick(r, 4) != 0, pick(r, 3) != 0});
    }
    const Totals totals = totals_of(rows);
    Words query;
    for (size_t w = pick(r, 5); w > 0; --w) query.push_back("w" + std::to_string(pick(r, 8)));
    const auto k = static_cast<uint32_t>(pick(r, 12));
    std::vector<std::pair<double, size_t>> want;
    std::vector<bool> has(n, false);
    for (size_t i = 0; i < n; ++i) {
      if (!rows[i].visible || !rows[i].allowed) continue;
      for (const auto& w : rows[i].text.words) {
        if (std::find(query.begin(), query.end(), w.word) != query.end()) has[i] = true;
      }
      if (has[i]) want.emplace_back(ref_score(rows, totals, query, i), i);
    }
    std::vector<std::pair<float, size_t>> first_answer;
    for (int way = 0; way < 4; ++way) {
      std::vector<uint32_t> cuts;
      for (size_t c = way == 0 ? 0 : pick(r, 6); c > 0; --c) cuts.push_back(static_cast<uint32_t>(pick(r, n + 1)));
      std::sort(cuts.begin(), cuts.end());
      const Split parts = split(rows, cuts, r);
      // Equal scores: the higher global row number first, so that insertion order cannot help.
      const auto tie = [&](const Hit& a, const Hit& b) { return parts.first[a.part] + a.row > parts.first[b.part] + b.row; };
      const TextResult got = test::must(search(parts.parts, totals, query, k, tie, kGoOn));
      REQUIRE_FALSE(got.stopped);
      REQUIRE(got.found.size() == parts.parts.size());
      for (size_t p = 0; p < got.found.size(); ++p) {
        REQUIRE(got.found[p].size() == parts.parts[p].source->row_count());
        for (uint32_t i = 0; i < got.found[p].size(); ++i) REQUIRE(got.found[p].test(i) == has[parts.first[p] + i]);
      }
      REQUIRE(got.hits.size() == std::min<size_t>(k, want.size()));
      std::vector<std::pair<float, size_t>> answer;
      for (const Hit& h : got.hits) {
        const size_t row = parts.first[h.part] + h.row;
        REQUIRE(has[row]);
        REQUIRE(static_cast<double>(h.score) == doctest::Approx(ref_score(rows, totals, query, row)).epsilon(1e-5));
        if (!answer.empty()) {
          REQUIRE(answer.back().first >= h.score);
          if (answer.back().first == h.score) {
            ++ties_seen;
            REQUIRE(answer.back().second > row);
          }
        }
        answer.emplace_back(h.score, row);
      }
      hits_seen += answer.size();
      if (way == 0) first_answer = answer;
      REQUIRE(answer == first_answer);  // bit for bit
      // No row outside the answer may beat the last one.
      if (!answer.empty() && answer.size() == k) {
        for (const auto& [score, row] : want) {
          const size_t number = row;
          const bool in = std::any_of(answer.begin(), answer.end(), [&](const auto& a) { return a.second == number; });
          if (in) continue;
          REQUIRE(score <= static_cast<double>(answer.back().first) * (1 + 1e-5));
        }
      }
    }
  }
  MESSAGE("hits: ", hits_seen, " ties: ", ties_seen);
  CHECK(hits_seen > 1000);
  CHECK(ties_seen > 100);
}

TEST_CASE("review: the order of the query words does not change a score") {
  // Five words, because a sum of two floats does not depend on the order.
  Rng r(test::seed_or(77));
  size_t different = 0;
  for (int round = 0; round < 200; ++round) {
    std::vector<Row> rows;
    for (size_t i = 0; i < 30; ++i) {
      std::string text;
      for (size_t w = 1 + pick(r, 20); w > 0; --w) text += "w" + std::to_string(pick(r, 9)) + " ";
      rows.push_back({count_words(text), true, true});
    }
    const Split parts = split(rows, {}, r);
    Words query = {"w1", "w2", "w3", "w4", "w5"};
    const auto tie = [](const Hit& a, const Hit& b) { return a.row < b.row; };
    const auto one = test::must(search(parts.parts, totals_of(rows), query, 30, tie, kGoOn));
    std::shuffle(query.begin(), query.end(), r);
    const auto two = test::must(search(parts.parts, totals_of(rows), query, 30, tie, kGoOn));
    REQUIRE(one.hits.size() == two.hits.size());
    for (size_t i = 0; i < one.hits.size(); ++i) {
      if (one.hits[i].row != two.hits[i].row || one.hits[i].score != two.hits[i].score) {
        ++different;
        break;
      }
    }
  }
  MESSAGE("queries whose answer changed with the word order: ", different, " of 200");
  CHECK(different == 0);
}

TEST_CASE("review: empty queries, empty parts and zero totals give a clean answer") {
  const auto tie = [](const Hit& a, const Hit& b) { return a.row < b.row; };
  CHECK(test::must(search({}, {}, {"a"}, 10, tie, kGoOn)).hits.empty());
  GrowingText text(kKey);
  text.add_row(count_words("a b"));
  text.add_row({});
  const Part part{&text, Bitmap(2, true), Bitmap(2, true)};
  CHECK(test::must(search({part}, {1, 2}, {}, 10, tie, kGoOn)).hits.empty());
  CHECK(test::must(search({part}, {1, 2}, {"a"}, 0, tie, kGoOn)).hits.empty());
  CHECK(test::must(search({part}, {1, 2}, {"a"}, 0xFFFFFFFFU, tie, kGoOn)).hits.size() == 1);
  CHECK_CODE(search({Part{nullptr, Bitmap(2), Bitmap(2)}}, {1, 2}, {"a"}, 1, tie, kGoOn).status(), Code::kInvalidArgument);
  CHECK_CODE(search({Part{&text, Bitmap(1), Bitmap(2)}}, {1, 2}, {"a"}, 1, tie, kGoOn).status(), Code::kInvalidArgument);
  CHECK_CODE(search({Part{&text, Bitmap(2), Bitmap(3)}}, {1, 2}, {"a"}, 1, tie, kGoOn).status(), Code::kInvalidArgument);
}

TEST_CASE("review: should_stop is asked before each list and stops the search") {
  GrowingText text(kKey);
  text.add_row(count_words("a b c"));
  const Part part{&text, Bitmap(1, true), Bitmap(1, true)};
  const std::vector<Part> parts = {part, part};
  const auto tie = [](const Hit& a, const Hit& b) { return std::pair(a.part, a.row) < std::pair(b.part, b.row); };
  int total = 0;
  CHECK_FALSE(test::must(search(parts, {2, 6}, {"a", "b", "c"}, 9, tie, [&] { ++total; return false; })).stopped);
  MESSAGE("asked ", total, " times for 3 words in 2 parts");
  for (int stop_at = 0; stop_at < total; ++stop_at) {
    int asked = 0;
    const auto got = test::must(search(parts, {2, 6}, {"a", "b", "c"}, 9, tie, [&] { return asked++ == stop_at; }));
    CHECK(got.stopped);
    CHECK(asked == stop_at + 1);  // not asked again after the answer yes
    if (got.hits.size() == 2) CHECK(got.hits[0].score == got.hits[1].score);  // only finished words count
  }
}

TEST_CASE("review: changed bytes of a sealed text are refused or stay consistent") {
  Rng r(test::seed_or(3));
  size_t accepted = 0;
  for (int round = 0; round < 40'000; ++round) {
    const size_t n = 1 + pick(r, 12);
    std::vector<Counted> texts;
    for (size_t i = 0; i < n; ++i) {
      std::string text;
      for (size_t w = pick(r, 8); w > 0; --w) text += (pick(r, 5) == 0 ? "é" : "w") + std::to_string(pick(r, 5)) + " ";
      texts.push_back(count_words(text));
    }
    ByteWriter out;
    SealedText::build(texts, kKey).write(out);
    Bytes bytes = out.take();
    for (size_t c = 1 + pick(r, 2); c > 0; --c) {
      if (pick(r, 2) == 0) bytes[pick(r, bytes.size())] = static_cast<uint8_t>(r());
      else bytes[pick(r, bytes.size())] ^= static_cast<uint8_t>(1U << pick(r, 8));
    }
    if (pick(r, 10) == 0) bytes.resize(pick(r, bytes.size() + 1));
    if (pick(r, 20) == 0) bytes.push_back(0);
    auto back = SealedText::read(bytes, static_cast<uint32_t>(n));
    if (!back.ok()) {
      REQUIRE(back.status().code() == Code::kDamaged);
      continue;
    }
    ++accepted;
    const SealedText& sealed = back.value();
    REQUIRE(sealed.row_count() == n);
    for (const std::string word : {"w0", "w1", "w2", "w3", "w4", "é0", "é1", "", "zz", "a"}) {
      int64_t last = -1;
      sealed.visit(word, [&](const Posting& p) {
        REQUIRE(int64_t{p.row} > last);
        REQUIRE(p.row < n);
        REQUIRE(p.count > 0);
        REQUIRE(p.count <= sealed.length_of(p.row));
        last = p.row;
      });
    }
    ByteWriter second;
    sealed.write(second);
    // A varint may be padded, so the bytes can differ. The content must not.
    const Bytes clean = second.take();
    ByteWriter third;
    test::must(SealedText::read(clean, static_cast<uint32_t>(n))).write(third);
    CHECK(third.take() == clean);
    CHECK(clean.size() <= bytes.size());
  }
  MESSAGE("accepted ", accepted);
  CHECK(accepted > 100);
}

TEST_CASE("review: memory_bytes of a sealed text counts words, lists and lengths") {
  const SealedText text = SealedText::build(std::vector<Counted>(10'000, count_words("a b c d")), kKey);
  CHECK(text.memory_bytes() >= 10'000 * (4 * 2 + 4));  // four entries of two bytes and one length for each row
}

TEST_CASE("review: several threads may search one source") {
  std::vector<Counted> texts;
  GrowingText growing(kKey);
  Rng r(8);
  for (int i = 0; i < 300; ++i) {
    std::string text;
    for (int w = 0; w < 10; ++w) text += "w" + std::to_string(pick(r, 20)) + " ";
    texts.push_back(count_words(text));
    growing.add_row(texts.back());
  }
  const SealedText sealed = SealedText::build(texts, kKey);
  const std::vector<Part> parts = {{&growing, Bitmap(300, true), Bitmap(300, true)}, {&sealed, Bitmap(300, true), Bitmap(300, true)}};
  const auto tie = [](const Hit& a, const Hit& b) { return std::pair(a.part, a.row) < std::pair(b.part, b.row); };
  const auto run = [&] {
    std::vector<std::pair<uint32_t, float>> all;
    for (int i = 0; i < 20; ++i) {
      const auto result = search(parts, {600, 6000}, {"w" + std::to_string(i), "w3"}, 50, tie, kGoOn);
      for (const Hit& h : result.value().hits) all.emplace_back(h.part * 300 + h.row, h.score);
    }
    return all;
  };
  const auto want = run();
  std::vector<std::vector<std::pair<uint32_t, float>>> got(4);
  std::vector<std::thread> threads;
  for (auto& g : got) threads.emplace_back([&] { g = run(); });
  for (auto& t : threads) t.join();
  for (const auto& g : got) CHECK(g == want);
}
