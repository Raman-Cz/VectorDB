// Makes the keyword index of a new segment from the indexes of the rows that go into it.
//
// The texts are not needed: each index already knows which row has which word, and how often. So a
// merge costs no second split into words, and it never holds more than the rows of one word. That
// matters: the words of 1,000,000 texts would take more than 1 GiB.
#include <algorithm>
#include <optional>

#include "base/check.h"
#include "base/plant.h"
#include "text/text.h"

namespace vw::text {
namespace {

constexpr uint32_t kNotPicked = 0xFFFFFFFF;

class Joiner {
 public:
  explicit Joiner(const std::vector<PickedRows>& parts) {
    for (const PickedRows& part : parts) {
      if (part.source != nullptr) add_part(part);
      rows_ += static_cast<uint32_t>(part.rows.size());
    }
  }
  uint32_t rows() const { return rows_; }

  // Calls visit(word, rows) for each word that a new row has. Words and rows rise.
  template <class Visit>
  Status each_word(const Visit& visit) const {
    std::vector<std::unique_ptr<WordCursor>> cursors;
    for (const Part& part : parts_) cursors.push_back(part.source->words());
    std::vector<Posting> rows;
    while (const std::optional<std::string_view> word = lowest_word(cursors)) {
      rows.clear();
      for (size_t i = 0; i < cursors.size(); ++i) {
        if (cursors[i]->at_end() || cursors[i]->word() != *word) continue;
        cursors[i]->visit([&](const Posting& posting) {
          const uint32_t row = parts_[i].new_row[posting.row];
          if (row != kNotPicked) rows.push_back({row, posting.count});
        });
        cursors[i]->next();
      }
      if (rows.empty() && !VW_PLANT("text.join_keeps_lost_words")) continue;  // every row with this word is gone
      const auto by_row = [](const Posting& a, const Posting& b) { return a.row < b.row; };
      if (!std::is_sorted(rows.begin(), rows.end(), by_row)) std::sort(rows.begin(), rows.end(), by_row);
      VW_TRY(visit(*word, rows));
    }
    return {};
  }

 private:
  struct Part {
    const Source* source = nullptr;
    std::vector<uint32_t> new_row;  // for each row of the source
  };

  void add_part(const PickedRows& picked) {
    Part& part = parts_.emplace_back();
    part.source = picked.source;
    part.new_row.assign(picked.source->row_count(), kNotPicked);
    uint32_t next = VW_PLANT("text.join_mixes_parts") ? 0 : rows_;
    for (const uint32_t row : picked.rows) {
      VW_CHECK(row < part.new_row.size() && part.new_row[row] == kNotPicked);
      part.new_row[row] = next++;
    }
  }

  // The lowest word that a cursor stands on. There are only a few cursors, so a loop is enough.
  static std::optional<std::string_view> lowest_word(const std::vector<std::unique_ptr<WordCursor>>& cursors) {
    std::optional<std::string_view> lowest;
    for (const auto& cursor : cursors) {
      if (!cursor->at_end() && (!lowest || cursor->word() < *lowest)) lowest = cursor->word();
    }
    return lowest;
  }

  std::vector<Part> parts_;
  uint32_t rows_ = 0;
};

void write_list(ByteWriter& out, const std::vector<Posting>& rows) {
  uint32_t last = 0;
  for (const Posting& posting : rows) {
    out.put_varint(posting.row - last);
    out.put_varint(posting.count);
    last = posting.row;
  }
}

}  // namespace

// The layout is the one of SealedText::write. The number of words and the length of each list stand
// before the lists, so this walks over all words three times. The other way is to hold all lists in
// memory.
Status write_joined(const std::vector<PickedRows>& parts, ByteWriter& out,
                    const std::function<Status(ByteWriter&)>& drain) {
  const Joiner joiner(parts);
  uint64_t words = 0;
  VW_TRY(joiner.each_word([&](std::string_view, const std::vector<Posting>&) -> Status {
    ++words;
    return {};
  }));
  out.put(joiner.rows());
  out.put(words);
  VW_TRY(joiner.each_word([&](std::string_view word, const std::vector<Posting>& rows) {
    ByteWriter list;
    write_list(list, rows);
    out.put_varint(word.size());
    out.put_bytes(as_bytes(word));
    out.put_varint(list.size());
    return drain(out);
  }));
  VW_TRY(joiner.each_word([&](std::string_view, const std::vector<Posting>& rows) {
    write_list(out, rows);
    return drain(out);
  }));
  for (const PickedRows& part : parts) {
    for (const uint32_t row : part.rows) {
      out.put_varint(part.source == nullptr ? 0 : part.source->length_of(row));
      VW_TRY(drain(out));
    }
  }
  return {};
}

}  // namespace vw::text
