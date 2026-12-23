// Keyword search: words, posting lists and BM25.
// Promise: a score depends only on the visible rows, never on how they are spread over segments.
// Design: docs/DESIGN.md section 10.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/bitmap.h"
#include "base/bytes.h"
#include "base/checksum.h"
#include "base/status.h"
#include "base/utf8.h"

namespace vw::text {

using vw::valid_utf8;

inline constexpr uint32_t kMaxWordBytes = 128;

// Lower-case runs of letters, marks and digits. Chinese, Japanese and Korean runs become pairs of
// characters (a single character stays one word). A mark belongs to the character before it, so a
// word never starts with a mark. Digits are the Unicode decimal digits: `²` is not one of them.
// The zero-width joiner and non-joiner (U+200D, U+200C) are left out, as if they were not there.
// Words above 128 bytes are cut after a whole character; the rest is dropped. The input must be
// valid UTF-8.
std::vector<std::string> words_of(std::string_view text);

struct WordCount {
  std::string word;
  uint32_t count;
};
// What the index needs from one text. Callers compute it outside every lock.
struct Counted {
  std::vector<WordCount> words;  // sorted by word, each word once
  uint32_t length = 0;           // number of words: the sum of the counts
};
Counted count_words(std::string_view text);

struct Posting {
  uint32_t row;
  uint32_t count;
};

// Stands on one word of a source after the other, in rising order. The source must not change
// meanwhile. word(), visit() and next() need a word, so only before at_end().
class WordCursor {
 public:
  virtual ~WordCursor() = default;
  virtual bool at_end() const = 0;
  virtual std::string_view word() const = 0;  // valid as long as the source
  virtual void visit(const std::function<void(const Posting&)>& visit) const = 0;  // its rows, rising
  virtual void next() = 0;
};

// One text field of one segment or memtable.
class Source {
 public:
  virtual ~Source() = default;
  // Calls `visit` for each row with this word, in row order. Reads nothing else. Every row is below
  // row_count().
  virtual void visit(std::string_view word, const std::function<void(const Posting&)>& visit) const = 0;
  virtual uint32_t length_of(uint32_t row) const = 0;  // 0 if the row has no text
  virtual uint32_t row_count() const = 0;
  virtual std::unique_ptr<WordCursor> words() const = 0;
};

// Spreads words over a hash table. Clients choose the words. The key must be secret: then nobody
// can choose words that all land in one place and make every write slow.
class WordHash {
 public:
  using is_transparent = void;  // a string_view finds a string
  explicit WordHash(const HashKey& key) : key_(key) {}
  size_t operator()(std::string_view word) const { return siphash(as_bytes(word), key_); }

 private:
  HashKey key_;
};

// Grows by one row at a time, in row order. The caller provides the locking.
class GrowingText final : public Source {
 public:
  explicit GrowingText(const HashKey& key) : lists_(0, WordHash(key)) {}
  void add_row(const Counted& text);  // an empty Counted for a row without text
  void visit(std::string_view word, const std::function<void(const Posting&)>& visit) const override;
  uint32_t length_of(uint32_t row) const override;
  uint32_t row_count() const override;
  std::unique_ptr<WordCursor> words() const override;  // it sorts all words first
  uint64_t memory_bytes() const;
  // The memory that a SealedText with the same rows needs, about.
  uint64_t sealed_bytes() const;

 private:
  using Lists = std::unordered_map<std::string, std::vector<Posting>, WordHash, std::equal_to<>>;
  class Cursor;
  Lists lists_;
  std::vector<uint32_t> lengths_;
  uint64_t bytes_ = 0;
  uint64_t word_bytes_ = 0;
  uint64_t postings_ = 0;
};

// Sealed form for a segment.
class SealedText final : public Source {
 public:
  // rows[i] is the text of row i, as count_words returned it. This is the plain way, and it holds
  // everything in memory. The engine uses write_joined, and the tests compare the two.
  static SealedText build(const std::vector<Counted>& rows, const HashKey& key);
  void write(ByteWriter& out) const;
  static Result<SealedText> read(ByteSpan bytes, uint32_t row_count);
  void visit(std::string_view word, const std::function<void(const Posting&)>& visit) const override;
  uint32_t length_of(uint32_t row) const override;
  uint32_t row_count() const override;
  std::unique_ptr<WordCursor> words() const override;
  uint64_t memory_bytes() const;

 private:
  class Cursor;
  uint32_t word_count() const { return static_cast<uint32_t>(word_starts_.size() - 1); }
  std::string_view word(uint32_t number) const;
  ByteSpan list(uint32_t number) const;
  Status read_words(ByteReader& in);
  Status check_lists(ByteReader& in, uint32_t row_count);

  std::string words_;                  // all distinct words, sorted, one after the other
  std::vector<uint32_t> word_starts_ = {0};  // one more than there are words; a segment is at most 1 GiB
  std::vector<uint64_t> list_starts_ = {0};  // one more than there are words
  Bytes lists_;                        // row gaps and counts as varints
  std::vector<uint32_t> lengths_;
};

// Rows of one source that go into a new index, in this order, each row once. Null: these rows have
// no text in this field.
struct PickedRows {
  const Source* source = nullptr;
  std::span<const uint32_t> rows;
};
// Writes the stored form of the index over all picked rows: first the rows of parts[0], then those
// of parts[1], and so on. SealedText::build makes the same bytes from the texts of these rows.
// `drain` is called often, and it may empty `out`. Then the memory for this is 4 bytes for each row
// of the sources, 8 for each row with the most frequent word, and what the cursors need.
Status write_joined(const std::vector<PickedRows>& parts, ByteWriter& out,
                    const std::function<Status(ByteWriter&)>& drain);

// Totals over the visible rows that have text in this field. The engine keeps them.
struct Totals {
  uint64_t rows = 0;
  uint64_t words = 0;
};

// Both bitmaps have exactly source->row_count() bits. A memtable can hold rows that are newer than
// the snapshot: their bits are 0. So the caller makes the bitmaps under the same lock as the search.
struct Part {
  const Source* source;
  Bitmap visible;  // rows of the snapshot; they decide the word statistics
  Bitmap allowed;  // rows that pass the filter; a row that is not visible is never returned
};

struct Hit {
  uint32_t part;
  uint32_t row;
  float score;
};

struct TextResult {
  std::vector<Hit> hits;       // best first, at most k
  std::vector<Bitmap> found;   // for each part: allowed rows with at least one query word
  bool stopped = false;        // then the scores hold only the words that were finished
};

// BM25 with k1 = 1.2 and b = 0.75 over one text field. Repeated query words count once.
// idf = ln(1 + (N - n + 0.5) / (n + 0.5)). `tie_before` orders equal scores.
// `totals` must describe the visible rows of `parts`. `should_stop` is asked before each list.
// kInvalidArgument: a part has no source, or a bitmap has another size than its source.
Result<TextResult> search(const std::vector<Part>& parts, const Totals& totals,
                          const std::vector<std::string>& query_words, uint32_t k,
                          const std::function<bool(const Hit&, const Hit&)>& tie_before,
                          const std::function<bool()>& should_stop);

}  // namespace vw::text
