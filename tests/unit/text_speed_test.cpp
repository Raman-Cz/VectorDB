// Measures BM25. Not part of a normal run: test_text -tc="speed*" --no-skip
#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>
#include <tuple>

#include "test_util.h"
#include "text/text.h"

using namespace vw;
using namespace vw::text;

namespace {

template <class Work>
void measure(const char* name, int runs, const Work& work) {
  std::vector<double> times;
  for (int run = 0; run < runs; ++run) {
    const auto start = std::chrono::steady_clock::now();
    work();
    times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
  }
  std::sort(times.begin(), times.end());
  MESSAGE(std::string(name), ": median ", times[times.size() / 2], " ms, best ", times.front(), " ms, worst ", times.back(), " ms");
}

}  // namespace

TEST_CASE("speed: a query of two words over 100,000 short texts" * doctest::skip()) {
  constexpr uint32_t kRows = 100'000;
  std::mt19937_64 random(1);
  // Word i of 50,000 has a share of about 1 / i, as in natural text. Each text has 20 words.
  std::uniform_real_distribution<double> uniform(0, std::log(50'000.0));
  std::vector<std::string> texts(kRows);
  for (std::string& text : texts) {
    for (int i = 0; i < 20; ++i) text += "w" + std::to_string(static_cast<int>(std::exp(uniform(random)))) + " ";
  }
  std::vector<Counted> rows(kRows);
  measure("split and count all texts", 1, [&] { std::transform(texts.begin(), texts.end(), rows.begin(), count_words); });
  GrowingText growing;
  measure("add all rows to a growing index", 1, [&] { for (const Counted& row : rows) growing.add_row(row); });
  SealedText sealed;
  measure("build the sealed index", 1, [&] { sealed = SealedText::build(rows); });
  ByteWriter out;
  sealed.write(out);
  measure("read and check the sealed index", 5, [&] { REQUIRE(SealedText::read(out.span(), kRows).ok()); });
  MESSAGE("stored bytes: ", out.size(), ", growing memory: ", growing.memory_bytes(), ", sealed memory: ", sealed.memory_bytes());

  const Totals totals = {kRows, uint64_t{kRows} * 20};
  const auto lower_row = [](const Hit& a, const Hit& b) { return a.row < b.row; };
  const auto query = [&](const Source& source, const std::vector<std::string>& words) {
    const Part part = {&source, Bitmap(kRows, true), Bitmap(kRows, true)};
    return test::must(search({part}, totals, words, 10, lower_row, [] { return false; }));
  };
  MESSAGE("rows found: w1 w2 ", query(sealed, {"w1", "w2"}).found[0].count(), ", w50 w300 ",
          query(sealed, {"w50", "w300"}).found[0].count());
  measure("sealed, two very common words", 25, [&] { query(sealed, {"w1", "w2"}); });
  measure("sealed, two ordinary words", 25, [&] { query(sealed, {"w50", "w300"}); });
  measure("growing, two very common words", 25, [&] { query(growing, {"w1", "w2"}); });
}
