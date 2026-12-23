// The index of a new segment, made from the indexes of the rows that go into it. The plain way, from
// the texts of these rows, must give the same bytes.
#include <algorithm>
#include <memory>
#include <random>

#include "test_util.h"
#include "text/text.h"

using namespace vw;
using namespace vw::text;

namespace {

const HashKey kKey = {1, 2, 3};

size_t pick(std::mt19937_64& random, size_t bound) { return random() % bound; }

// One source with its texts, and the rows of it that go into the new index.
struct Input {
  std::vector<Counted> texts;
  std::unique_ptr<Source> source;  // null: these rows have no text
  std::vector<uint32_t> rows;
};

std::unique_ptr<Source> source_of(const std::vector<Counted>& texts, bool sealed) {
  if (sealed) return std::make_unique<SealedText>(SealedText::build(texts, kKey));
  auto growing = std::make_unique<GrowingText>(kKey);
  for (const Counted& text : texts) growing->add_row(text);
  return growing;
}

Bytes plain(const std::vector<Input>& inputs) {
  std::vector<Counted> texts;
  for (const Input& input : inputs) {
    for (const uint32_t row : input.rows) texts.push_back(input.source ? input.texts[row] : Counted());
  }
  ByteWriter out;
  SealedText::build(texts, kKey).write(out);
  return out.take();
}

std::vector<PickedRows> parts_of(const std::vector<Input>& inputs) {
  std::vector<PickedRows> parts;
  for (const Input& input : inputs) parts.push_back({input.source.get(), input.rows});
  return parts;
}

Bytes joined(const std::vector<Input>& inputs, size_t piece) {
  Bytes all;
  const auto drain = [&](ByteWriter& out) -> Status {
    if (out.size() < piece) return {};
    const Bytes bytes = out.take();
    out = ByteWriter();
    all.insert(all.end(), bytes.begin(), bytes.end());
    return {};
  };
  ByteWriter out;
  REQUIRE_OK(write_joined(parts_of(inputs), out, drain));
  all.insert(all.end(), out.span().begin(), out.span().end());
  return all;
}

Input input_of(const std::vector<std::string>& texts, std::vector<uint32_t> rows, bool sealed) {
  Input input;
  for (const std::string& text : texts) input.texts.push_back(count_words(text));
  input.source = source_of(input.texts, sealed);
  input.rows = std::move(rows);
  return input;
}

}  // namespace

TEST_CASE("a joined index has the same bytes as one that is built from the texts") {
  std::mt19937_64 random(test::seed_or(5));
  int with_lost_words = 0;
  for (int round = 0; round < 1500; ++round) {
    CAPTURE(round);
    std::vector<Input> inputs(pick(random, 5));
    for (Input& input : inputs) {
      const size_t rows = pick(random, 40);
      for (size_t i = 0; i < rows; ++i) {
        std::string text;
        for (size_t w = pick(random, 10); w > 0; --w) text += (pick(random, 4) == 0 ? "é" : "w") + std::to_string(pick(random, 30)) + " ";
        input.texts.push_back(count_words(text));
        if (pick(random, 3) != 0) input.rows.push_back(static_cast<uint32_t>(i));
      }
      if (pick(random, 3) == 0) std::shuffle(input.rows.begin(), input.rows.end(), random);
      if (pick(random, 6) != 0) input.source = source_of(input.texts, pick(random, 2) == 0);
      with_lost_words += input.source != nullptr && input.rows.size() < rows / 2 ? 1 : 0;
    }
    const Bytes expected = plain(inputs);
    REQUIRE(joined(inputs, SIZE_MAX) == expected);
    REQUIRE(joined(inputs, 1 + pick(random, 100)) == expected);
  }
  CHECK(with_lost_words > 50);
}

TEST_CASE("a word whose rows are all gone is not in the joined index") {
  for (const bool sealed : {false, true}) {
    std::vector<Input> inputs;
    inputs.push_back(input_of({"red fox", "blue fox"}, {1}, sealed));
    inputs.push_back(input_of({"green", "red"}, {0}, sealed));
    const Bytes bytes = joined(inputs, SIZE_MAX);
    const SealedText text = test::must(SealedText::read(bytes, 2));
    std::vector<std::string> words;
    for (const auto cursor = text.words(); !cursor->at_end(); cursor->next()) words.emplace_back(cursor->word());
    CHECK(words == std::vector<std::string>{"blue", "fox", "green"});
    CHECK(text.length_of(0) == 2);
    CHECK(text.length_of(1) == 1);
  }
}

TEST_CASE("the words of a source come in rising order, each with its rows") {
  const std::vector<std::string> texts = {"b a c a", "", "c", "a é"};
  for (const bool sealed : {false, true}) {
    const Input input = input_of(texts, {}, sealed);
    std::string seen;
    for (const auto cursor = input.source->words(); !cursor->at_end(); cursor->next()) {
      seen += std::string(cursor->word()) + ":";
      cursor->visit([&](const Posting& posting) { seen += std::to_string(posting.row) + "x" + std::to_string(posting.count) + " "; });
    }
    CHECK(seen == "a:0x2 3x1 b:0x1 c:0x1 2x1 é:3x1 ");
  }
  CHECK(GrowingText(kKey).words()->at_end());
  CHECK(SealedText().words()->at_end());
}

TEST_CASE("an error of drain ends the join at once") {
  std::vector<Input> inputs;
  inputs.push_back(input_of({"a b c", "d e f"}, {0, 1}, true));
  for (int fail_at = 1; fail_at <= 14; ++fail_at) {  // 6 words, 6 lists, 2 lengths
    int calls = 0;
    ByteWriter out;
    const auto drain = [&](ByteWriter&) { return ++calls == fail_at ? Status(Code::kIoError, "full") : Status(); };
    CHECK_CODE(write_joined(parts_of(inputs), out, drain), Code::kIoError);
    CHECK(calls == fail_at);
  }
}

TEST_CASE("sealed_bytes of a growing index is near the memory of the sealed one") {
  std::mt19937_64 random(test::seed_or(9));
  for (const size_t vocabulary : {100UL, 100'000UL, 1'000'000'000UL}) {
    CAPTURE(vocabulary);
    std::vector<Counted> texts;
    for (int row = 0; row < 20'000; ++row) {
      std::string text;
      for (int w = 0; w < 20; ++w) text += "word" + std::to_string(pick(random, vocabulary)) + " ";
      texts.push_back(count_words(text));
    }
    GrowingText growing(kKey);
    for (const Counted& text : texts) growing.add_row(text);
    ByteWriter out;
    SealedText::build(texts, kKey).write(out);
    const auto real = static_cast<double>(test::must(SealedText::read(out.span(), 20'000)).memory_bytes());
    const auto said = static_cast<double>(growing.sealed_bytes());
    CHECK(said >= real);
    CHECK(said <= 2 * real);
  }
}
