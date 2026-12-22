// BM25 against values worked out by hand, against a plain reference, and over different parts.
#include <algorithm>
#include <cmath>
#include <memory>
#include <random>
#include <set>
#include <tuple>

#include "test_util.h"
#include "text/text.h"

using namespace vw;
using namespace vw::text;

namespace {

const HashKey kKey = {1, 2, 3};

const auto kNeverStop = [] { return false; };
const auto kLowerRowFirst = [](const Hit& a, const Hit& b) { return std::tie(a.part, a.row) < std::tie(b.part, b.row); };

struct Row {
  std::string text;
  bool deleted = false;
  bool allowed = true;
};

struct Ranked {
  uint32_t id;  // position in the list of rows, the same for every split into parts
  float score;
  friend bool operator==(const Ranked&, const Ranked&) = default;
};

std::unique_ptr<Source> make_source(const std::vector<Counted>& texts, bool sealed) {
  if (sealed) {
    ByteWriter out;
    SealedText::build(texts, kKey).write(out);
    return std::make_unique<SealedText>(test::must(SealedText::read(out.span(), static_cast<uint32_t>(texts.size()))));
  }
  auto growing = std::make_unique<GrowingText>(kKey);
  for (const Counted& text : texts) growing->add_row(text);
  return growing;
}

Totals totals_of(const std::vector<Row>& rows) {
  Totals totals;
  for (const Row& row : rows) {
    const uint32_t length = count_words(row.text).length;
    if (row.deleted || length == 0) continue;
    ++totals.rows;
    totals.words += length;
  }
  return totals;
}

// Searches after a split into parts: row i goes to part part_of[i]. Every second part is sealed.
std::vector<Ranked> run(const std::vector<Row>& rows, const std::vector<uint32_t>& part_of, uint32_t part_count,
                        const std::vector<std::string>& query, uint32_t k) {
  std::vector<std::vector<uint32_t>> ids(part_count);
  for (uint32_t id = 0; id < rows.size(); ++id) ids[part_of[id]].push_back(id);
  std::vector<std::unique_ptr<Source>> sources;
  std::vector<Part> parts;
  for (uint32_t p = 0; p < part_count; ++p) {
    std::vector<Counted> texts;
    Bitmap visible(static_cast<uint32_t>(ids[p].size()));
    Bitmap allowed(visible.size());
    for (uint32_t i = 0; i < ids[p].size(); ++i) {
      const Row& row = rows[ids[p][i]];
      texts.push_back(count_words(row.text));
      if (!row.deleted) visible.set(i);
      if (row.allowed) allowed.set(i);  // also for deleted rows: search must not return them
    }
    sources.push_back(make_source(texts, p % 2 == 0));
    parts.push_back({sources.back().get(), visible, allowed});
  }
  const auto lower_id_first = [&](const Hit& a, const Hit& b) { return ids[a.part][a.row] < ids[b.part][b.row]; };
  const TextResult result = test::must(search(parts, totals_of(rows), query, k, lower_id_first, kNeverStop));
  CHECK_FALSE(result.stopped);
  std::vector<Ranked> ranked;
  for (const Hit& hit : result.hits) ranked.push_back({ids[hit.part][hit.row], hit.score});
  // `found` holds exactly the allowed rows with a query word.
  std::set<uint32_t> found;
  for (uint32_t p = 0; p < part_count; ++p) result.found[p].for_each([&](uint32_t row) { found.insert(ids[p][row]); });
  for (uint32_t id = 0; id < rows.size(); ++id) {
    const std::vector<std::string> words = words_of(rows[id].text);
    const bool has_word = std::find_first_of(words.begin(), words.end(), query.begin(), query.end()) != words.end();
    REQUIRE(found.contains(id) == (has_word && !rows[id].deleted && rows[id].allowed));
  }
  return ranked;
}

std::vector<Ranked> run(const std::vector<Row>& rows, const std::vector<std::string>& query, uint32_t k = 100) {
  return run(rows, std::vector<uint32_t>(rows.size(), 0), 1, query, k);
}

// The formula of the header, written as plainly as possible: no index, one row at a time.
double reference(const std::vector<Row>& rows, const std::set<std::string>& query, const Row& row) {
  double row_count = 0, word_count = 0;
  for (const Row& other : rows) {
    const auto words = words_of(other.text);
    if (other.deleted || words.empty()) continue;
    row_count += 1;
    word_count += static_cast<double>(words.size());
  }
  const auto words = words_of(row.text);
  if (words.empty()) return 0;  // if no row has text, the average length below would be 0 / 0
  double score = 0;
  for (const std::string& word : query) {
    const auto times = static_cast<double>(std::count(words.begin(), words.end(), word));
    double rows_with_word = 0;
    for (const Row& other : rows) {
      const auto others = words_of(other.text);
      if (!other.deleted && std::find(others.begin(), others.end(), word) != others.end()) rows_with_word += 1;
    }
    const double idf = std::log(1 + (row_count - rows_with_word + 0.5) / (rows_with_word + 0.5));
    const double relative_length = static_cast<double>(words.size()) / (word_count / row_count);
    score += idf * times * 2.2 / (times + 1.2 * (0.25 + 0.75 * relative_length));
  }
  return score;
}

}  // namespace

TEST_CASE("BM25 gives the values worked out by hand") {
  // 3 rows, 6 words, average length 2.
  const std::vector<Row> rows = {{"cat"}, {"cat cat dog"}, {"dog bird"}};
  // cat is in 2 rows: idf = ln(1 + 1.5 / 2.5) = ln 1.6 = 0.4700036.
  // Row 0: 1 * 2.2 / (1 + 1.2 * (0.25 + 0.75 * 1 / 2)) = 2.2 / 1.75 = 1.2571429
  // Row 1: 2 * 2.2 / (2 + 1.2 * (0.25 + 0.75 * 3 / 2)) = 4.4 / 3.65 = 1.2054795
  const auto cat = run(rows, {"cat"});
  REQUIRE(cat.size() == 2);
  CHECK(cat[0].id == 0);
  CHECK(cat[0].score == doctest::Approx(0.5908617).epsilon(1e-6));
  CHECK(cat[1].id == 1);
  CHECK(cat[1].score == doctest::Approx(0.5665797).epsilon(1e-6));
  // bird is in 1 row: idf = ln(1 + 2.5 / 1.5) = 0.9808293. Row 2 has the average length: factor 1.
  CHECK(run(rows, {"bird"}).at(0).score == doctest::Approx(0.9808293).epsilon(1e-6));
  // dog in row 1: 0.4700036 * 2.2 / 2.65 = 0.3901917, added to 0.5665797.
  const auto both = run(rows, {"dog", "cat"});
  REQUIRE(both.size() == 3);
  CHECK(both[0].id == 1);
  CHECK(both[0].score == doctest::Approx(0.9567714).epsilon(1e-6));
  CHECK(both[1].id == 0);
  CHECK(both[2].id == 2);
  CHECK(both[2].score == doctest::Approx(0.4700036).epsilon(1e-6));
}

TEST_CASE("a deleted row does not change a score before a merge removes it") {
  // The numbers of finding S13 in plan-b-search.md: with deleted rows counted, blue comes first.
  std::vector<Row> rows;
  for (int i = 0; i < 10; ++i) rows.push_back({"red"});
  for (int i = 0; i < 12; ++i) rows.push_back({"blue"});
  for (int i = 0; i < 978; ++i) rows.push_back({"other"});
  std::vector<Row> with_deleted = rows;
  for (int i = 0; i < 10; ++i) with_deleted.push_back({"red", true});
  const auto after = run(rows, {"red", "blue"});
  REQUIRE(after.size() == 22);
  CHECK(after[0].id == 0);
  CHECK(after[0].score == doctest::Approx(4.557).epsilon(1e-3));
  CHECK(after[10].score == doctest::Approx(4.383).epsilon(1e-3));
  CHECK(run(with_deleted, {"red", "blue"}) == after);
}

TEST_CASE("word statistics ignore the filter") {
  const std::vector<Row> rows = {{"cat"}, {"cat cat dog"}, {"dog bird"}};
  std::vector<Row> filtered = rows;
  filtered[0].allowed = false;
  const auto hits = run(filtered, {"cat"});
  REQUIRE(hits.size() == 1);
  CHECK(hits[0] == run(rows, {"cat"})[1]);
}

TEST_CASE("a query word counts once, and the order of the words does not matter") {
  const std::vector<Row> rows = {{"cat dog"}, {"cat"}, {"dog dog bird"}, {"fish"}};
  const auto expected = run(rows, {"cat", "dog"});
  CHECK(run(rows, {"dog", "cat", "dog", "cat", "cat"}) == expected);
  CHECK(run(rows, {"cat", "unknown", "dog"}) == expected);
  CHECK(run(rows, {"unknown"}).empty());
  CHECK(run(rows, {}).empty());
}

TEST_CASE("equal scores are ordered by the caller, also at the cut") {
  std::vector<Row> rows;
  for (int i = 0; i < 50; ++i) rows.push_back({i % 2 == 0 ? "same" : "other"});
  std::vector<uint32_t> part_of;
  for (uint32_t i = 0; i < 50; ++i) part_of.push_back((i * 7) % 5);
  const auto hits = run(rows, part_of, 5, {"same"}, 10);
  REQUIRE(hits.size() == 10);
  for (uint32_t i = 0; i < 10; ++i) CHECK(hits[i].id == 2 * i);
  CHECK(run(rows, part_of, 5, {"same"}, 0).empty());
}

TEST_CASE("scores equal a plain reference, for any split into parts and any deleted rows") {
  const uint64_t seed = test::seed_or(99);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  const std::vector<std::string> vocabulary = {"a", "b", "c", "404", "e1234", "北京", "किताब", "x", "y", "z"};
  for (int round = 0; round < 60; ++round) {
    std::vector<Row> rows(1 + random() % 90);
    for (Row& row : rows) {
      for (uint64_t i = random() % 12; i > 0; --i) {
        // The product makes the first words more common than the last ones.
        row.text += vocabulary[random() % vocabulary.size() * (random() % vocabulary.size()) / vocabulary.size()] + " ";
      }
      row.deleted = round % 2 == 1 && random() % 3 == 0;
      row.allowed = round % 3 != 0 || random() % 2 == 0;
    }
    std::vector<std::string> query;
    for (uint64_t i = 1 + random() % 5; i > 0; --i) query.push_back(vocabulary[random() % vocabulary.size()]);
    const auto k = static_cast<uint32_t>(1 + random() % 20);
    const std::vector<Ranked> whole = run(rows, query, k);

    // Exactly the same rows, order and float scores after every split.
    for (uint32_t part_count : {2U, 7U}) {
      std::vector<uint32_t> part_of;
      for (size_t i = 0; i < rows.size(); ++i) part_of.push_back(static_cast<uint32_t>(random() % part_count));
      REQUIRE(run(rows, part_of, part_count, query, k) == whole);
    }

    // The same without the deleted rows, as after a merge.
    std::vector<Row> merged;
    std::vector<uint32_t> old_ids;
    for (uint32_t id = 0; id < rows.size(); ++id) {
      if (rows[id].deleted) continue;
      merged.push_back(rows[id]);
      old_ids.push_back(id);
    }
    std::vector<Ranked> after_merge = run(merged, query, k);
    for (Ranked& hit : after_merge) hit.id = old_ids[hit.id];
    REQUIRE(after_merge == whole);

    const std::set<std::string> distinct(query.begin(), query.end());
    std::set<uint32_t> returned;
    for (size_t i = 0; i < whole.size(); ++i) {
      REQUIRE(whole[i].score == doctest::Approx(reference(rows, distinct, rows[whole[i].id])).epsilon(1e-6));
      if (i > 0 && whole[i - 1].score == whole[i].score) REQUIRE(whole[i - 1].id < whole[i].id);
      if (i > 0) REQUIRE(whole[i - 1].score >= whole[i].score);
      returned.insert(whole[i].id);
    }
    size_t possible = 0;
    for (uint32_t id = 0; id < rows.size(); ++id) {
      const double score = reference(rows, distinct, rows[id]);
      if (rows[id].deleted || !rows[id].allowed || score == 0) continue;
      ++possible;
      if (returned.contains(id)) continue;
      REQUIRE_FALSE(whole.empty());
      REQUIRE(score <= whole.back().score * (1 + 1e-6));
    }
    REQUIRE(whole.size() == std::min<size_t>(k, possible));
  }
}

TEST_CASE("search refuses a bitmap of another size than its source, and a part without a source") {
  // Rows 63 and 64 hold the word, so one row more or less also changes the words of a bitmap.
  for (uint32_t rows : {1U, 64U, 65U}) {
    const std::vector<Counted> texts(rows, count_words("cat"));
    for (const bool sealed : {false, true}) {
      const std::unique_ptr<Source> source = make_source(texts, sealed);
      for (uint32_t visible : {rows - 1, rows, rows + 1}) {
        for (uint32_t allowed : {rows - 1, rows, rows + 1}) {
          CAPTURE(rows);
          CAPTURE(visible);
          CAPTURE(allowed);
          const Part good = {source.get(), Bitmap(rows, true), Bitmap(rows, true)};
          const Part part = {source.get(), Bitmap(visible, true), Bitmap(allowed, true)};
          const auto result = search({good, part}, {2 * rows, 2 * rows}, {"cat"}, 200, kLowerRowFirst, kNeverStop);
          if (visible == rows && allowed == rows) {
            CHECK(test::must(result).hits.size() == 2 * rows);
          } else {
            CHECK_CODE(result.status(), Code::kInvalidArgument);
          }
        }
      }
    }
  }
  const auto no_source = search({{nullptr, Bitmap(1), Bitmap(1)}}, {1, 1}, {"cat"}, 1, kLowerRowFirst, kNeverStop);
  CHECK_CODE(no_source.status(), Code::kInvalidArgument);
}

TEST_CASE("an allowed row that is not visible is not returned") {
  const SealedText text = SealedText::build(std::vector<Counted>(3, count_words("cat")), kKey);
  Bitmap visible(3, true);
  visible.clear(1);
  const Part part = {&text, visible, Bitmap(3, true)};
  const auto result = test::must(search({part}, {2, 2}, {"cat"}, 10, kLowerRowFirst, kNeverStop));
  REQUIRE(result.hits.size() == 2);
  CHECK(result.hits[0].row == 0);
  CHECK(result.hits[1].row == 2);
  CHECK(result.found[0] == visible);
}

TEST_CASE("rows that a memtable receives after the snapshot change nothing") {
  GrowingText text(kKey);
  text.add_row(count_words("cat"));
  text.add_row(count_words("dog"));
  const auto search_snapshot = [&] {  // the snapshot shows rows 0 and 1; newer rows are not visible
    Bitmap visible(text.row_count());
    visible.set(0);
    visible.set(1);
    return test::must(search({{&text, visible, visible}}, {2, 2}, {"cat"}, 10, kLowerRowFirst, kNeverStop));
  };
  const TextResult before = search_snapshot();
  for (int i = 0; i < 200; ++i) text.add_row(count_words("cat cat"));
  const TextResult after = search_snapshot();
  REQUIRE(before.hits.size() == 1);
  REQUIRE(after.hits.size() == 1);
  CHECK(after.hits[0].row == 0);
  CHECK(after.hits[0].score == before.hits[0].score);
}

TEST_CASE("a search without any text gives no hits") {
  const GrowingText empty(kKey);
  CHECK(test::must(search({}, {}, {"cat"}, 10, kLowerRowFirst, kNeverStop)).hits.empty());
  const auto result = test::must(search({{&empty, {}, {}}}, {}, {"cat"}, 10, kLowerRowFirst, kNeverStop));
  CHECK(result.hits.empty());
  CHECK(result.found.size() == 1);
}

TEST_CASE("a stopped search keeps only the words that it finished") {
  const std::vector<Counted> texts = {count_words("cat"), count_words("cat dog"), count_words("dog")};
  const SealedText text = SealedText::build(texts, kKey);
  const std::vector<Part> parts(2, {&text, Bitmap(3, true), Bitmap(3, true)});
  const auto stop_at = [&](int allowed_calls) {
    const auto stop = [&] { return allowed_calls-- == 0; };
    return test::must(search(parts, {6, 8}, {"cat", "dog"}, 10, kLowerRowFirst, stop));
  };
  const TextResult nothing = stop_at(1);  // stops inside the first word
  CHECK(nothing.stopped);
  CHECK(nothing.hits.empty());
  const TextResult first_word = stop_at(3);  // stops inside the second word
  CHECK(first_word.stopped);
  const TextResult only_cat = test::must(search(parts, {6, 8}, {"cat"}, 10, kLowerRowFirst, kNeverStop));
  REQUIRE(first_word.hits.size() == only_cat.hits.size());
  for (size_t i = 0; i < only_cat.hits.size(); ++i) CHECK(first_word.hits[i].score == only_cat.hits[i].score);
  CHECK(first_word.found == only_cat.found);
  CHECK_FALSE(stop_at(4).stopped);
}
