// Target "text_index": the bytes of the keyword lists of one text field.
// Lists that are read name only rows that exist, give each word its rows in order, and give the
// same scores as the same words in memory, also if the rows are spread over two parts.
#include <algorithm>
#include <cmath>

#include "base/check.h"
#include "fuzz_sections.h"
#include "text/text.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

constexpr HashKey kKey = {1, 2, 3};
constexpr uint32_t kMaxRows = 1024;  // more rows cost time and add no new case

// The same lists, and behind them the lengths that fit to them. A random change never hits a list
// and its lengths together, so without this the check of the lengths hides all other checks.
Bytes with_right_lengths(ByteSpan bytes) {
  ByteReader in(bytes);
  const auto row_count = in.get<uint32_t>();
  const auto word_count = in.get<uint64_t>();
  std::vector<uint64_t> list_sizes;
  for (uint64_t i = 0; i < word_count && in.ok(); ++i) {
    (void)in.get_bytes(in.get_varint());
    list_sizes.push_back(in.get_varint());
  }
  std::vector<uint64_t> lengths(std::min(row_count, kMaxRows));
  for (const uint64_t size : list_sizes) {
    ByteReader list(in.get_bytes(size));
    uint64_t row = 0;
    while (list.ok() && !list.at_end()) {
      row += list.get_varint();
      const uint64_t count = list.get_varint();
      if (row < lengths.size()) lengths[row] += count;
    }
  }
  ByteWriter out;
  out.put_bytes(bytes.first(bytes.size() - in.remaining()));
  for (const uint64_t length : lengths) out.put_varint(length);
  return in.ok() ? out.take() : Bytes(bytes.begin(), bytes.end());
}

// The words of the stored form, read by this file. See "Layout" in src/text/text_index.cpp.
std::vector<std::string> stored_words(ByteSpan bytes) {
  ByteReader in(bytes.subspan(4));
  std::vector<std::string> words(in.get<uint64_t>());
  for (std::string& word : words) {
    word = as_text(in.get_bytes(in.get_varint()));
    (void)in.get_varint();
  }
  VW_CHECK(in.ok());
  return words;
}

// The words of each row, from visit(). It checks what visit() promises.
std::vector<text::Counted> rows_of(const text::SealedText& index, const std::vector<std::string>& words) {
  std::vector<text::Counted> rows(index.row_count());
  for (const std::string& word : words) {
    uint64_t next = 0;
    index.visit(word, [&](const text::Posting& posting) {
      VW_CHECK(posting.row >= next && posting.row < rows.size() && posting.count > 0);
      next = uint64_t{posting.row} + 1;
      rows[posting.row].words.push_back({word, posting.count});
      rows[posting.row].length += posting.count;
    });
    VW_CHECK(next > 0);
  }
  for (uint32_t row = 0; row < rows.size(); ++row) VW_CHECK(rows[row].length == index.length_of(row));
  return rows;
}

struct Answer {
  std::vector<std::pair<uint32_t, float>> hits;  // row and score
  std::vector<uint32_t> found;
  friend bool operator==(const Answer&, const Answer&) = default;
};

// Searches in sources that hold the rows one after the other. Every `hidden`-th row is deleted, and
// every `refused`-th row fails the filter.
Answer search(const std::vector<const text::Source*>& sources, const std::vector<text::Counted>& rows,
              const std::vector<std::string>& query, uint32_t k, uint32_t hidden, uint32_t refused) {
  text::Totals totals;
  std::vector<text::Part> parts;
  std::vector<uint32_t> first_rows;
  uint32_t row = 0;
  for (const text::Source* source : sources) {
    first_rows.push_back(row);
    text::Part part{source, Bitmap(source->row_count()), Bitmap(source->row_count())};
    for (uint32_t i = 0; i < source->row_count(); ++i, ++row) {
      if (row % refused != 0) part.allowed.set(i);
      if (row % hidden == 0) continue;
      part.visible.set(i);
      if (rows[row].length > 0) ++totals.rows;
      totals.words += rows[row].length;
    }
    parts.push_back(std::move(part));
  }
  const auto global = [&](const text::Hit& hit) { return first_rows[hit.part] + hit.row; };
  const auto result = text::search(
      parts, totals, query, k, [&](const text::Hit& a, const text::Hit& b) { return global(a) < global(b); },
      [] { return false; });
  VW_CHECK(result.ok() && !result->stopped && result->hits.size() <= k);
  Answer answer;
  for (const text::Hit& hit : result->hits) {
    VW_CHECK(parts[hit.part].visible.test(hit.row) && parts[hit.part].allowed.test(hit.row));
    VW_CHECK(std::isfinite(hit.score) && hit.score >= 0);
    VW_CHECK(answer.hits.empty() || answer.hits.back().second >= hit.score);
    answer.hits.emplace_back(global(hit), hit.score);
  }
  for (size_t p = 0; p < parts.size(); ++p) {
    result->found[p].for_each([&](uint32_t i) { answer.found.push_back(first_rows[p] + i); });
  }
  VW_CHECK(answer.hits.size() == std::min<size_t>(k, answer.found.size()));
  return answer;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Sections sections = unpack({data, size});
  const Section* params = find(sections, "params");
  const Section* bytes = find(sections, "words");
  if (params == nullptr || bytes == nullptr) return 0;
  ByteReader in(params->bytes);
  const uint32_t row_count = in.get<uint16_t>() % (kMaxRows + 1);
  const Bytes stored = in.get<uint8_t>() % 4 == 0 ? bytes->bytes : with_right_lengths(bytes->bytes);
  const auto index = text::SealedText::read(stored, row_count);
  if (!index.ok()) {
    VW_CHECK(index.status().code() == Code::kDamaged);
    return 0;
  }
  VW_CHECK(index->row_count() == row_count);
  const std::vector<std::string> words = stored_words(stored);
  const std::vector<text::Counted> rows = rows_of(index.value(), words);

  // Four words of the index, one that is not there, and one of them twice.
  std::vector<std::string> query = {"not there"};
  for (int i = 0; i < 4 && !words.empty(); ++i) query.push_back(words[in.get<uint8_t>() % words.size()]);
  query.push_back(query.back());
  const uint32_t k = in.get<uint8_t>();
  const uint32_t hidden = 2 + in.get<uint8_t>() % 50;
  const uint32_t refused = 2 + in.get<uint8_t>() % 50;
  const uint32_t cut = row_count == 0 ? 0 : in.get<uint16_t>() % row_count;

  text::GrowingText first(kKey);
  text::GrowingText second(kKey);
  for (uint32_t row = 0; row < row_count; ++row) (row < cut ? first : second).add_row(rows[row]);
  const text::SealedText again = text::SealedText::build(rows, kKey);
  const Answer answer = search({&index.value()}, rows, query, k, hidden, refused);
  VW_CHECK(answer == search({&again}, rows, query, k, hidden, refused));
  VW_CHECK(answer == search({&first, &second}, rows, query, k, hidden, refused));
  return 0;
}
