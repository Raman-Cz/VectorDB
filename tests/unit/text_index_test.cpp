// The growing and the sealed keyword index, and stored bytes that somebody else may have written.
#include <map>
#include <random>

#include "test_util.h"
#include "text/text.h"

using namespace vw;
using namespace vw::text;

namespace {

const HashKey kKey = {1, 2, 3};

using Lists = std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>>;

Lists lists_of(const Source& source, const std::vector<std::string>& words) {
  Lists lists;
  for (const std::string& word : words) {
    source.visit(word, [&](const Posting& posting) { lists[word].emplace_back(posting.row, posting.count); });
  }
  return lists;
}

Bytes stored(const SealedText& text) {
  ByteWriter out;
  text.write(out);
  return out.take();
}

const std::vector<Counted> kSample = {count_words("the cat and the dog"), {}, count_words("北京 error 404"),
                                      count_words("the the the end")};
const std::vector<std::string> kSampleWords = {"404", "and", "cat", "dog", "end", "error", "the", "北京"};

}  // namespace

TEST_CASE("count_words sorts the words and counts copies") {
  const Counted counted = count_words("b a B c b");
  REQUIRE(counted.words.size() == 3);
  CHECK(counted.words[0].word == "a");
  CHECK(counted.words[1].word == "b");
  CHECK(counted.words[1].count == 3);
  CHECK(counted.length == 5);
  CHECK(count_words(" . ").words.empty());
}

TEST_CASE("the growing and the sealed index give the same lists") {
  GrowingText growing(kKey);
  for (const Counted& row : kSample) growing.add_row(row);
  const SealedText built = SealedText::build(kSample, kKey);
  const SealedText read = test::must(SealedText::read(stored(built), 4));
  const Lists expected = {{"404", {{2, 1}}}, {"and", {{0, 1}}}, {"cat", {{0, 1}}}, {"dog", {{0, 1}}},
                          {"end", {{3, 1}}}, {"error", {{2, 1}}}, {"the", {{0, 2}, {3, 3}}}, {"北京", {{2, 1}}}};
  for (const Source* source : std::initializer_list<const Source*>{&growing, &built, &read}) {
    CHECK(lists_of(*source, kSampleWords) == expected);
    CHECK(lists_of(*source, {"", "a", "zzz", "th", "them", "\xFF"}).empty());
    CHECK(source->row_count() == 4);
    CHECK(source->length_of(0) == 5);
    CHECK(source->length_of(1) == 0);
    CHECK(source->length_of(3) == 4);
    CHECK(source->length_of(4) == 0);
  }
  CHECK(stored(read) == stored(built));
}

TEST_CASE("random texts give the same lists in both forms") {
  const uint64_t seed = test::seed_or(21);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  std::vector<std::string> words;
  for (int i = 0; i < 300; ++i) words.push_back("w" + std::to_string(i));
  GrowingText growing(kKey);
  std::vector<Counted> rows;
  for (int row = 0; row < 2000; ++row) {
    std::string text;
    for (uint64_t i = random() % 20; i > 0; --i) text += words[random() % (1 + random() % words.size())] + " ";
    rows.push_back(count_words(text));
    growing.add_row(rows.back());
  }
  const SealedText sealed = test::must(SealedText::read(stored(SealedText::build(rows, kKey)), 2000));
  CHECK(lists_of(sealed, words) == lists_of(growing, words));
  for (uint32_t row = 0; row < 2000; ++row) REQUIRE(sealed.length_of(row) == growing.length_of(row));
  CHECK(sealed.memory_bytes() < growing.memory_bytes());
}

TEST_CASE("an index without rows or without words survives a round trip") {
  CHECK(SealedText::read(stored(SealedText::build({}, kKey)), 0).ok());
  const SealedText empty = test::must(SealedText::read(stored(SealedText::build(std::vector<Counted>(3), kKey)), 3));
  CHECK(empty.row_count() == 3);
  CHECK(lists_of(empty, {"a"}).empty());
}

TEST_CASE("memory_bytes grows with the postings and with long words") {
  GrowingText text(kKey);
  const uint64_t empty = text.memory_bytes();
  text.add_row(count_words(std::string(100, 'x')));
  const uint64_t one = text.memory_bytes();
  CHECK(one > empty + 100);
  for (int i = 0; i < 1000; ++i) text.add_row(count_words("again"));
  CHECK(text.memory_bytes() > one + 1000 * (sizeof(Posting) + sizeof(uint32_t)));
}

TEST_CASE("a sealed index refuses wrong words, lists, rows and lengths") {
  struct Parts {
    uint32_t rows = 3;
    uint64_t word_count = 2;
    std::vector<std::string> words = {"a", "b"};
    std::vector<std::vector<uint64_t>> lists = {{0, 1, 2, 1}, {1, 2}};  // gap, count, gap, count
    std::vector<uint64_t> lengths = {1, 2, 1};
    uint64_t extra_list_bytes = 0;
  };
  const auto accepts = [](const Parts& parts) {
    ByteWriter out;
    ByteWriter all_lists;
    out.put(parts.rows);
    out.put(parts.word_count);
    for (size_t i = 0; i < parts.words.size(); ++i) {
      ByteWriter list;
      for (uint64_t number : parts.lists[i]) list.put_varint(number);
      out.put_varint(parts.words[i].size());
      out.put_bytes(as_bytes(parts.words[i]));
      out.put_varint(list.size() + parts.extra_list_bytes);
      all_lists.put_bytes(list.span());
    }
    out.put_bytes(all_lists.span());
    for (uint64_t length : parts.lengths) out.put_varint(length);
    const Result<SealedText> text = SealedText::read(out.span(), 3);
    if (!text.ok()) CHECK(text.status().code() == Code::kDamaged);
    return text.ok();
  };
  CHECK(accepts({}));
  CHECK_FALSE(accepts({.lists = {{0, 1, 3, 1}, {1, 2}}, .lengths = {1, 2, 0}}));  // row 3 of 3 rows
  CHECK_FALSE(accepts({.lists = {{0, 1, UINT64_MAX, 1}, {1, 2}}}));
  CHECK_FALSE(accepts({.lists = {{1, 1, UINT64_MAX, 1}, {1, 2}}, .lengths = {1, 3, 0}}));  // the row number wraps to 0
  CHECK_FALSE(accepts({.lists = {{0, 1, 0, 1}, {1, 2}}, .lengths = {2, 2, 0}}));  // row 0 twice
  CHECK_FALSE(accepts({.lists = {{0, 0, 2, 1}, {1, 2}}, .lengths = {0, 2, 1}}));  // a count of 0
  CHECK_FALSE(accepts({.lists = {{0, 1ULL << 32, 2, 1}, {1, 2}}, .lengths = {1ULL << 32, 2, 1}}));
  CHECK_FALSE(accepts({.lists = {{0, UINT32_MAX}, {0, UINT32_MAX}}, .lengths = {2ULL * UINT32_MAX, 0, 0}}));
  CHECK_FALSE(accepts({.lists = {{0, 1, 2, 1}, {}}, .lengths = {1, 0, 1}}));  // a word without rows
  CHECK_FALSE(accepts({.lists = {{0, 1, 2}, {1, 2}}}));                       // an entry that is cut
  CHECK_FALSE(accepts({.lengths = {1, 2, 2}}));                               // a wrong length
  CHECK_FALSE(accepts({.lengths = {1, 2}}));
  CHECK_FALSE(accepts({.lengths = {1, 2, 1, 0}}));
  CHECK_FALSE(accepts({.rows = 4, .lengths = {1, 2, 1, 0}}));
  CHECK_FALSE(accepts({.word_count = 3}));
  CHECK_FALSE(accepts({.word_count = UINT64_MAX}));
  CHECK_FALSE(accepts({.words = {"b", "a"}}));
  CHECK_FALSE(accepts({.words = {"a", "a"}}));
  CHECK_FALSE(accepts({.words = {"", "b"}}));
  CHECK_FALSE(accepts({.words = {"a", "b\xFF"}}));
  CHECK_FALSE(accepts({.words = {"a", std::string(129, 'b')}}));
  CHECK(accepts({.words = {"a", std::string(128, 'b')}}));
  CHECK_FALSE(accepts({.extra_list_bytes = 1}));
  CHECK_FALSE(accepts({.extra_list_bytes = UINT64_MAX / 2}));  // the sum wraps
}

TEST_CASE("a row count above the bytes is refused before memory is reserved") {
  ByteWriter out;
  out.put(UINT32_MAX);
  out.put(uint64_t{0});
  CHECK_CODE(SealedText::read(out.span(), UINT32_MAX).status(), Code::kDamaged);
}

TEST_CASE("a damaged sealed index never breaks a reader") {
  const uint64_t seed = test::seed_or(31);
  CAPTURE(seed);
  const Bytes good = stored(SealedText::build(kSample, kKey));
  uint64_t accepted = 0;
  const auto check = [&](const Bytes& bytes) {
    const Result<SealedText> text = SealedText::read(bytes, 4);
    if (!text.ok()) return;
    ++accepted;
    std::vector<uint64_t> sums(4);
    for (const std::string& word : kSampleWords) {
      int64_t last = -1;
      text->visit(word, [&](const Posting& posting) {
        REQUIRE(posting.row < 4);
        REQUIRE(int64_t{posting.row} > last);
        REQUIRE(posting.count > 0);
        last = posting.row;
        sums[posting.row] += posting.count;
      });
    }
    for (uint32_t row = 0; row < 4; ++row) REQUIRE(sums[row] <= text->length_of(row));
  };
  for (size_t size = 0; size < good.size(); ++size) check(Bytes(good.begin(), good.begin() + static_cast<long>(size)));
  CHECK(accepted == 0);  // no shorter form is complete
  for (size_t at = 0; at < good.size(); ++at) {
    for (int value = 0; value < 256; ++value) {
      Bytes changed = good;
      changed[at] = static_cast<uint8_t>(value);
      check(changed);
    }
  }
  std::mt19937_64 random(seed);
  for (int round = 0; round < 30'000; ++round) {
    Bytes changed = good;
    for (uint64_t changes = 1 + random() % 4; changes > 0 && !changed.empty(); --changes) {
      const auto at = static_cast<long>(random() % changed.size());
      switch (random() % 3) {
        case 0: changed[static_cast<size_t>(at)] = static_cast<uint8_t>(random()); break;
        case 1: changed.erase(changed.begin() + at); break;
        default: changed.insert(changed.begin() + at, static_cast<uint8_t>(random() % 5)); break;
      }
    }
    check(changed);
  }
  CHECK(accepted > 100);
}
