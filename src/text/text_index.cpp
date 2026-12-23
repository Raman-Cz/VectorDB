#include <algorithm>
#include <limits>

#include "base/check.h"
#include "base/plant.h"
#include "text/text.h"

namespace vw::text {
namespace {

constexpr uint64_t kMaxCount = std::numeric_limits<uint32_t>::max();
// A hash node holds two pointers, or a pointer and the hash, beside its key and value.
constexpr uint64_t kNodeOverhead = 2 * sizeof(void*);

// Decodes one stored list. It checks nothing about the values; SealedText::check_lists does.
class ListReader {
 public:
  explicit ListReader(ByteSpan bytes) : in_(bytes) {}
  // False at the end, and also if the bytes are damaged. Then ok() is false.
  bool next() {
    if (in_.at_end()) return false;
    gap = in_.get_varint();
    count = in_.get_varint();
    return in_.ok();
  }
  bool ok() const { return in_.ok(); }

  uint64_t gap = 0;  // distance to the row before; for the first entry the row itself
  uint64_t count = 0;

 private:
  ByteReader in_;
};

// For a list that check_lists has accepted.
void visit_list(ByteSpan list, const std::function<void(const Posting&)>& visit) {
  ListReader entries(list);
  uint32_t row = 0;
  while (entries.next()) {
    row += static_cast<uint32_t>(entries.gap);
    visit({row, static_cast<uint32_t>(entries.count)});
  }
}

struct ListBuilder {
  ByteWriter bytes;
  uint32_t last_row = 0;
};

uint64_t heap_bytes(const std::string& text) {
  return text.capacity() > std::string().capacity() ? text.capacity() + 1 : 0;
}

}  // namespace

void GrowingText::add_row(const Counted& text) {
  const auto row = static_cast<uint32_t>(lengths_.size());
  lengths_.push_back(text.length);
  for (const WordCount& item : text.words) {
    const auto [entry, is_new] = lists_.try_emplace(item.word);
    std::vector<Posting>& list = entry->second;
    if (is_new) {
      bytes_ += sizeof(*entry) + kNodeOverhead + heap_bytes(entry->first);
      word_bytes_ += item.word.size();
    }
    ++postings_;
    const size_t before = list.capacity();
    list.push_back({row, item.count});
    bytes_ += (list.capacity() - before) * sizeof(Posting);
  }
}

void GrowingText::visit(std::string_view word, const std::function<void(const Posting&)>& visit) const {
  const auto entry = lists_.find(word);
  if (entry == lists_.end()) return;
  for (const Posting& posting : entry->second) visit(posting);
}

uint32_t GrowingText::length_of(uint32_t row) const { return row < lengths_.size() ? lengths_[row] : 0; }

uint32_t GrowingText::row_count() const { return static_cast<uint32_t>(lengths_.size()); }

uint64_t GrowingText::memory_bytes() const {
  return bytes_ + lengths_.capacity() * sizeof(uint32_t) + lists_.bucket_count() * sizeof(void*);
}

uint64_t GrowingText::sealed_bytes() const {
  constexpr uint64_t kStarts = sizeof(uint32_t) + sizeof(uint64_t);  // of a word and of its list
  constexpr uint64_t kBytesPerPosting = 4;  // two small numbers; a gap above 2,097,151 needs more
  return lists_.size() * kStarts + word_bytes_ + postings_ * kBytesPerPosting + lengths_.size() * sizeof(uint32_t);
}

class GrowingText::Cursor final : public WordCursor {
 public:
  explicit Cursor(const Lists& lists) {
    sorted_.reserve(lists.size());
    for (const auto& entry : lists) sorted_.push_back(&entry);
    std::ranges::sort(sorted_, {}, [](const Lists::value_type* entry) -> const std::string& { return entry->first; });
  }
  bool at_end() const override { return at_ == sorted_.size(); }
  std::string_view word() const override { return sorted_[at_]->first; }
  void visit(const std::function<void(const Posting&)>& visit) const override {
    for (const Posting& posting : sorted_[at_]->second) visit(posting);
  }
  void next() override { ++at_; }

 private:
  std::vector<const Lists::value_type*> sorted_;
  size_t at_ = 0;
};

std::unique_ptr<WordCursor> GrowingText::words() const { return std::make_unique<Cursor>(lists_); }

SealedText SealedText::build(const std::vector<Counted>& rows, const HashKey& key) {
  // The views point into `rows`. Lists grow in stored form, so a build needs little extra memory.
  std::unordered_map<std::string_view, ListBuilder, WordHash, std::equal_to<>> builders(0, WordHash(key));
  SealedText text;
  text.lengths_.reserve(rows.size());
  for (uint32_t row = 0; row < rows.size(); ++row) {
    text.lengths_.push_back(rows[row].length);
    uint64_t sum = 0;
    for (const WordCount& item : rows[row].words) {
      ListBuilder& builder = builders[item.word];
      VW_CHECK(builder.bytes.size() == 0 || builder.last_row < row);  // each word once in a row
      sum += item.count;
      builder.bytes.put_varint(row - builder.last_row);
      builder.bytes.put_varint(item.count);
      builder.last_row = row;
    }
    VW_CHECK(sum == rows[row].length);  // read() would refuse the segment later
  }
  std::vector<std::string_view> sorted;
  sorted.reserve(builders.size());
  for (const auto& [word, builder] : builders) sorted.push_back(word);
  std::sort(sorted.begin(), sorted.end());
  for (std::string_view word : sorted) {
    const ByteSpan list = builders[word].bytes.span();
    text.words_.append(word);
    VW_CHECK(text.words_.size() <= kMaxCount);
    text.word_starts_.push_back(static_cast<uint32_t>(text.words_.size()));
    text.lists_.insert(text.lists_.end(), list.begin(), list.end());
    text.list_starts_.push_back(text.lists_.size());
  }
  return text;
}

std::string_view SealedText::word(uint32_t number) const {
  return std::string_view(words_).substr(word_starts_[number], word_starts_[number + 1] - word_starts_[number]);
}

ByteSpan SealedText::list(uint32_t number) const {
  return ByteSpan(lists_).subspan(list_starts_[number], list_starts_[number + 1] - list_starts_[number]);
}

// Layout: row count, word count, then for each word its length, its bytes and the length of its
// list. Then all lists, then the text length of each row.
void SealedText::write(ByteWriter& out) const {
  out.put(row_count());
  out.put(uint64_t{word_count()});
  for (uint32_t i = 0; i < word_count(); ++i) {
    out.put_varint(word(i).size());
    out.put_bytes(as_bytes(word(i)));
    out.put_varint(list(i).size());
  }
  out.put_bytes(lists_);
  for (uint32_t length : lengths_) out.put_varint(length);
}

Result<SealedText> SealedText::read(ByteSpan bytes, uint32_t row_count) {
  ByteReader in(bytes);
  SealedText text;
  if (in.get<uint32_t>() != row_count) return damaged("keyword index: wrong number of rows");
  VW_TRY(text.read_words(in));
  VW_TRY(text.check_lists(in, row_count));
  if (!in.at_end()) return damaged("keyword index: bytes after the end");
  return text;
}

Status SealedText::read_words(ByteReader& in) {
  const uint64_t count = in.get_count(3);  // each word takes 3 bytes or more
  // The exact memory, before the first word. A string or a list that grows takes up to twice as much.
  uint64_t words_size = 0;
  ByteReader sizes = in;
  for (uint64_t i = 0; i < count && sizes.ok(); ++i) {
    words_size += sizes.get_bytes(sizes.get_varint()).size();
    static_cast<void>(sizes.get_varint());  // the length of its list
  }
  words_.reserve(words_size);
  word_starts_.reserve(count + 1);
  list_starts_.reserve(count + 1);
  uint64_t lists_size = 0;
  for (uint64_t i = 0; i < count; ++i) {
    const uint64_t size = in.get_varint();
    if (size == 0 || size > kMaxWordBytes) return damaged("keyword index: bad word length");
    const std::string_view next = as_text(in.get_bytes(size));
    const uint64_t list_size = in.get_varint();
    if (!in.ok() || !valid_utf8(next)) return damaged("keyword index: bad word");
    if (i > 0 && next <= word(word_count() - 1)) return damaged("keyword index: words are not in order");
    if (!add_fits(lists_size, list_size, lists_size)) return damaged("keyword index: bad list length");
    if (words_.size() + size > kMaxCount) return damaged("keyword index: too many words");
    words_.append(next);
    word_starts_.push_back(static_cast<uint32_t>(words_.size()));
    list_starts_.push_back(lists_size);
  }
  const ByteSpan lists = in.get_bytes(lists_size);
  if (!in.ok()) return damaged("keyword index: too short");
  lists_.assign(lists.begin(), lists.end());
  return {};
}

// Reads every list once, so that visit() can trust them. The counts of a row must add up to its
// length: a wrong length would change scores without any other sign.
Status SealedText::check_lists(ByteReader& in, uint32_t row_count) {
  if (row_count > in.remaining()) return damaged("keyword index: too short");  // before the memory
  const bool skip_row_check = VW_PLANT("text.posting_row_unchecked");
  std::vector<uint64_t> sums(row_count);
  for (uint32_t i = 0; i < word_count(); ++i) {
    ListReader entries(list(i));
    uint64_t row = 0;
    bool first = true;
    while (entries.next()) {
      if (!first && entries.gap == 0) return damaged("keyword index: a row appears twice in a list");
      if (!add_fits(row, entries.gap, row)) return damaged("keyword index: bad row number");
      if (entries.count == 0 || entries.count > kMaxCount) return damaged("keyword index: bad word count");
      first = false;
      if (row < row_count) {
        sums[row] += entries.count;
      } else if (!skip_row_check) {
        return damaged("keyword index: row number is too high");
      }
    }
    if (!entries.ok() || first) return damaged("keyword index: bad list");
  }
  lengths_.reserve(row_count);
  for (uint64_t sum : sums) {
    if (in.get_varint() != sum || sum > kMaxCount) return damaged("keyword index: wrong text length");
    lengths_.push_back(static_cast<uint32_t>(sum));
  }
  return in.ok() ? Status() : damaged("keyword index: too short");
}

void SealedText::visit(std::string_view wanted, const std::function<void(const Posting&)>& visit) const {
  uint32_t low = 0;
  uint32_t high = word_count();
  while (low < high) {
    const uint32_t middle = low + (high - low) / 2;
    if (word(middle) < wanted) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  if (low == word_count() || word(low) != wanted) return;
  visit_list(list(low), visit);
}

class SealedText::Cursor final : public WordCursor {
 public:
  explicit Cursor(const SealedText& text) : text_(text) {}
  bool at_end() const override { return at_ == text_.word_count(); }
  std::string_view word() const override { return text_.word(at_); }
  void visit(const std::function<void(const Posting&)>& visit) const override { visit_list(text_.list(at_), visit); }
  void next() override { ++at_; }

 private:
  const SealedText& text_;
  uint32_t at_ = 0;
};

std::unique_ptr<WordCursor> SealedText::words() const { return std::make_unique<Cursor>(*this); }

uint32_t SealedText::length_of(uint32_t row) const { return row < lengths_.size() ? lengths_[row] : 0; }

uint32_t SealedText::row_count() const { return static_cast<uint32_t>(lengths_.size()); }

uint64_t SealedText::memory_bytes() const {
  return words_.capacity() + lists_.capacity() + word_starts_.capacity() * sizeof(uint32_t) +
         list_starts_.capacity() * sizeof(uint64_t) + lengths_.capacity() * sizeof(uint32_t);
}

}  // namespace vw::text
