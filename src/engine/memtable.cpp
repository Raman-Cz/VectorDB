#include "engine/memtable.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include "base/check.h"
#include "base/plant.h"
#include "base/utf8.h"
#include "engine/best_rows.h"
#include "engine/stable_array.h"

namespace vw {
namespace {

constexpr uint32_t kNoRow = UINT32_MAX;
constexpr uint32_t kSmallItems = 3;                 // the first blocks have 2^3 items
constexpr uint32_t kLargeItems = 10;                // the largest ones 2^10
constexpr uint64_t kVectorBlockBytes = 256 * 1024;  // a scan calls the kernels once for each block
constexpr uint64_t kFixedBytes = 8 * 1024;          // an empty memtable counts as this much
constexpr uint64_t kHashNodeBytes = 48;             // of the id table: two pointers, the id, the row

// When a row was written, and when it stopped to exist. Only `deleted` ever changes.
struct Life {
  uint64_t seq;
  std::atomic<uint64_t> deleted;
};
struct Record {
  const uint8_t* bytes;  // the id, then the metadata
  uint32_t id_size;
  uint32_t metadata_size;
  uint32_t first_text;
  uint32_t texts;
  uint32_t first_vector;
  uint32_t vectors;
  uint32_t older;  // the version of this id before this one, or kNoRow
};
struct TextPlace {
  const uint8_t* bytes;
  uint32_t field;
  uint32_t size;
};
struct VectorPlace {
  const float* values;
  uint32_t field;
  uint32_t dim;
};

// The vectors of one field, in blocks of their own. Slot i belongs to row *rows.at(i).
struct VectorBlocks {
  VectorBlocks(uint32_t the_field, index::Metric the_metric, uint32_t the_dim, const VectorBlocks* the_next)
      : field(the_field), metric(the_metric), dim(the_dim), next(the_next), values(dim, 0, largest(dim)),
        rows(1, 0, largest(dim)) {}
  static uint32_t largest(uint32_t dim) {
    const uint64_t vectors = kVectorBlockBytes / (uint64_t{dim} * sizeof(float));
    return static_cast<uint32_t>(std::bit_width(std::max<uint64_t>(vectors, 1))) - 1;
  }
  uint64_t memory_bytes() const { return sizeof(*this) + values.memory_bytes() + rows.memory_bytes(); }

  const uint32_t field;
  const index::Metric metric;
  const uint32_t dim;
  const VectorBlocks* const next;  // a list, because readers may walk it while a field is added
  StableArray<float> values;
  StableArray<uint32_t> rows;  // it has the same blocks as `values`
  std::atomic<uint32_t> count{0};
};

// The words of one text field. GrowingText numbers only the rows that have a text, so a rare field
// costs nothing for the other rows. This class turns its numbers into rows.
class FieldWords final : public text::Source {
 public:
  FieldWords(const HashKey& key, const std::atomic<uint32_t>& row_count) : words_(key), row_count_(row_count) {}

  void add(uint32_t row, const text::Counted& words) {
    rows_.push_back(row);
    words_.add_row(words);
  }
  void visit(std::string_view word, const std::function<void(const text::Posting&)>& visit) const override {
    words_.visit(word, [&](const text::Posting& posting) { visit({rows_[posting.row], posting.count}); });
  }
  uint32_t length_of(uint32_t row) const override {
    if (row < rows_.size() && rows_[row] == row) return words_.length_of(row);  // no gap so far
    const auto place = std::lower_bound(rows_.begin(), rows_.end(), row);
    if (place == rows_.end() || *place != row) return 0;
    return words_.length_of(static_cast<uint32_t>(place - rows_.begin()));
  }
  uint32_t row_count() const override { return row_count_.load(std::memory_order_acquire); }
  std::unique_ptr<text::WordCursor> words() const override { return std::make_unique<Cursor>(words_.words(), rows_); }
  uint64_t memory_bytes() const {
    return sizeof(*this) + 64 + words_.memory_bytes() + rows_.capacity() * sizeof(uint32_t);
  }
  uint64_t sealed_bytes() const { return words_.sealed_bytes(); }

 private:
  class Cursor final : public text::WordCursor {
   public:
    Cursor(std::unique_ptr<text::WordCursor> words, const std::vector<uint32_t>& rows)
        : words_(std::move(words)), rows_(rows) {}
    bool at_end() const override { return words_->at_end(); }
    std::string_view word() const override { return words_->word(); }
    void visit(const std::function<void(const text::Posting&)>& visit) const override {
      words_->visit([&](const text::Posting& posting) { visit({rows_[posting.row], posting.count}); });
    }
    void next() override { words_->next(); }

   private:
    const std::unique_ptr<text::WordCursor> words_;
    const std::vector<uint32_t>& rows_;
  };

  text::GrowingText words_;
  std::vector<uint32_t> rows_;  // rising
  const std::atomic<uint32_t>& row_count_;
};

struct IdHash {
  HashKey key;
  size_t operator()(std::string_view id) const { return siphash(as_bytes(id), key); }
};

}  // namespace

struct Memtable::Data {
  explicit Data(const HashKey& the_key)
      : key(the_key), lives(1, kSmallItems, kLargeItems), records(1, kSmallItems, kLargeItems),
        text_places(1, kSmallItems, kLargeItems), vector_places(1, kSmallItems, kLargeItems),
        ids(0, IdHash{the_key}) {}

  const VectorBlocks* vectors_of(uint32_t field) const {
    const VectorBlocks* blocks = first_field.load(std::memory_order_acquire);
    while (blocks != nullptr && blocks->field != field) blocks = blocks->next;
    return blocks;
  }
  const TextPlace* text_of(uint32_t field, uint32_t row) const {
    const Record& record = *records.at(row);
    for (uint32_t i = 0; i < record.texts; ++i) {
      const TextPlace* place = text_places.at(record.first_text + i);
      if (place->field == field) return place;
    }
    return nullptr;
  }
  std::string_view id_of(uint32_t row) const {
    const Record& record = *records.at(row);
    return as_text({record.bytes, record.id_size});
  }
  uint64_t deleted(uint32_t row) const { return lives.at(row)->deleted.load(std::memory_order_acquire); }
  bool visible(const Life& life, uint64_t seq) const {
    const uint64_t gone = life.deleted.load(std::memory_order_relaxed);
    return (life.seq <= seq || shows_newer) && (seq < gone || (shows_replaced && seq == gone));
  }

  void copy_row(const StoredRow& row, uint32_t number, uint64_t seq, uint32_t older);
  void copy_vector(const StoredVector& vector, uint32_t row);
  void count_memory();

  const HashKey key;
  // Rows that a reader may look at. It rises after everything about a row is in its place.
  std::atomic<uint32_t> count{0};
  std::atomic<uint64_t> memory{kFixedBytes};
  StableArray<Life> lives;
  StableArray<Record> records;
  StableArray<TextPlace> text_places;
  StableArray<VectorPlace> vector_places;
  StableBytes bytes;
  std::atomic<const VectorBlocks*> first_field{nullptr};
  std::vector<std::unique_ptr<VectorBlocks>> fields;  // the owner of that list; only the committer uses it

  mutable std::shared_mutex mutex;  // protects ids and words
  std::unordered_map<std::string_view, uint32_t, IdHash> ids;  // the newest version of each id
  std::map<uint32_t, FieldWords> words;                        // text field -> words

  // Planted bugs. They are read once here, because reading one takes a lock: that would hide a
  // race from the race detector.
  const bool shows_replaced = VW_PLANT("engine.replaced_row_still_visible");
  const bool shows_newer = VW_PLANT("engine.newer_row_visible");
  const bool forgets_older = VW_PLANT("engine.older_version_not_linked");
  const bool forgets_gaps = VW_PLANT("engine.memtable_slot_used_as_row");
};

void Memtable::Data::copy_vector(const StoredVector& vector, uint32_t row) {
  const auto blocks = std::ranges::find(fields, vector.field, [](const auto& f) { return f->field; });
  VW_CHECK(blocks != fields.end() && (*blocks)->dim == vector.values.size());
  float* values = (*blocks)->values.add();
  std::copy(vector.values.begin(), vector.values.end(), values);
  const uint32_t slot = (*blocks)->count.load(std::memory_order_relaxed);
  *(*blocks)->rows.add() = forgets_gaps ? slot : row;
  (*blocks)->count.store(slot + 1, std::memory_order_release);
  *vector_places.add() = {values, vector.field, (*blocks)->dim};
}

void Memtable::Data::copy_row(const StoredRow& row, uint32_t number, uint64_t seq, uint32_t older) {
  size_t size = row.id.size() + row.metadata.size();
  for (const StoredText& text : row.texts) size += text.text.size();
  const std::span<uint8_t> all = bytes.add(size);
  Record& record = *records.add();
  record = {all.data(), static_cast<uint32_t>(row.id.size()), static_cast<uint32_t>(row.metadata.size()),
            text_places.size(), static_cast<uint32_t>(row.texts.size()), vector_places.size(),
            static_cast<uint32_t>(row.vectors.size()), older};
  auto to = std::copy(as_bytes(row.id).begin(), as_bytes(row.id).end(), all.begin());
  to = std::copy(row.metadata.begin(), row.metadata.end(), to);
  for (const StoredText& text : row.texts) {
    *text_places.add() = {std::to_address(to), text.field, static_cast<uint32_t>(text.text.size())};
    to = std::copy(as_bytes(text.text).begin(), as_bytes(text.text).end(), to);
  }
  for (const StoredVector& vector : row.vectors) copy_vector(vector, number);
  Life& life = *lives.add();
  life.seq = seq;
  life.deleted.store(kNeverDeleted, std::memory_order_relaxed);
}

void Memtable::Data::count_memory() {
  uint64_t total = sizeof(Data) + lives.memory_bytes() + records.memory_bytes() + text_places.memory_bytes() +
                   vector_places.memory_bytes() + bytes.memory_bytes();
  for (const auto& blocks : fields) total += blocks->memory_bytes();
  for (const auto& [field, of_field] : words) total += of_field.memory_bytes();
  total += ids.size() * kHashNodeBytes + ids.bucket_count() * sizeof(void*);
  memory.store(std::max(total, kFixedBytes), std::memory_order_relaxed);
}

Memtable::Memtable(const HashKey& key) : data_(std::make_unique<Data>(key)) {}
Memtable::~Memtable() = default;

void Memtable::set_metric(uint32_t field, index::Metric metric, uint32_t dim) {
  if (const VectorBlocks* known = data_->vectors_of(field)) {
    VW_CHECK(known->metric == metric && known->dim == dim);
    return;
  }
  VW_CHECK(dim > 0 && dim <= store::kMaxDim);
  const VectorBlocks* next = data_->first_field.load(std::memory_order_relaxed);
  data_->fields.push_back(std::make_unique<VectorBlocks>(field, metric, dim, next));
  data_->first_field.store(data_->fields.back().get(), std::memory_order_release);
  data_->count_memory();
}

uint32_t Memtable::add(PreparedRow row, uint64_t seq) {
  Data& d = *data_;
  const uint32_t number = d.records.size();
  VW_CHECK(number < kNoRow);
  // Only this thread changes `ids`, so it may read them without the lock.
  const auto known = d.ids.find(std::string_view(row.stored.id));
  const uint32_t older = known == d.ids.end() ? kNoRow : known->second;
  VW_CHECK(older == kNoRow || d.deleted(older) <= seq);
  d.copy_row(row.stored, number, seq, d.forgets_older ? kNoRow : older);
  {
    std::unique_lock lock(d.mutex);
    if (known == d.ids.end()) {
      d.ids.emplace(d.id_of(number), number);
    } else {
      known->second = number;
    }
    for (const StoredText& text : row.stored.texts) {
      const auto counted = row.words.find(text.field);
      VW_CHECK(counted != row.words.end());
      d.words.try_emplace(text.field, d.key, d.count).first->second.add(number, counted->second);
    }
    // Under the lock, so that a search with the lock sees one number of rows from start to end.
    d.count.store(number + 1, std::memory_order_release);
  }
  d.count_memory();
  return number;
}

void Memtable::mark(uint32_t row, uint64_t seq) {
  VW_CHECK(row < row_count() && data_->deleted(row) == kNeverDeleted && data_->lives.at(row)->seq <= seq);
  // A reader with an older snapshot sees the old value or `seq`. Both are above its own seq.
  data_->lives.at(row)->deleted.store(seq, std::memory_order_release);
}

uint64_t Memtable::deleted_seq(uint32_t row) const {
  VW_CHECK(row < row_count());
  return data_->deleted(row);
}

// Every number here is an upper limit for a structure above: blocks waste at most 1/8, chunks of
// bytes at most 1/3, and vectors and hash tables at most the double. Each word and each text field
// could be a new one.
uint64_t Memtable::memory_needed(const PreparedRow& row) {
  uint64_t bytes = row.stored.id.size() + row.stored.metadata.size();
  uint64_t total = 2 * (sizeof(Life) + sizeof(Record)) + kHashNodeBytes + 3 * sizeof(void*) + 32;
  for (const StoredText& text : row.stored.texts) {
    bytes += text.text.size();
    total += sizeof(FieldWords) + 192 + 2 * sizeof(TextPlace) + 2 * (sizeof(uint32_t) + sizeof(uint32_t));
  }
  for (const auto& [field, words] : row.words) {
    for (const text::WordCount& item : words.words) {
      constexpr uint64_t kWord = sizeof(std::string) + sizeof(std::vector<text::Posting>) + 2 * sizeof(void*);
      total += kWord + 2 * sizeof(text::Posting) + 3 * sizeof(void*);
      if (item.word.size() > 15) total += item.word.size() + 32;
    }
  }
  for (const StoredVector& vector : row.stored.vectors) {
    const uint64_t size = vector.values.size() * sizeof(float);
    total += size + size / 8 + 160 + 2 * sizeof(VectorPlace);
  }
  return total + bytes + bytes / 3;
}

uint32_t Memtable::row_count() const { return data_->count.load(std::memory_order_acquire); }

std::string_view Memtable::id(uint32_t row) const { return data_->id_of(row); }

ByteSpan Memtable::metadata(uint32_t row) const {
  const Record& record = *data_->records.at(row);
  return {record.bytes + record.id_size, record.metadata_size};
}

std::span<const float> Memtable::vector(uint32_t field, uint32_t row) const {
  const Record& record = *data_->records.at(row);
  for (uint32_t i = 0; i < record.vectors; ++i) {
    const VectorPlace& place = *data_->vector_places.at(record.first_vector + i);
    if (place.field == field) return {place.values, place.dim};
  }
  return {};
}

Result<std::optional<std::string>> Memtable::text(uint32_t field, uint32_t row) const {
  const TextPlace* place = data_->text_of(field, row);
  if (place == nullptr) return std::optional<std::string>();
  return std::optional<std::string>(as_text({place->bytes, place->size}));
}

Result<std::unique_ptr<TextReader>> Memtable::open_texts() const {
  struct Reader final : TextReader {
    explicit Reader(const Memtable& the_table) : table(the_table) {}
    Result<std::optional<std::string>> text(uint32_t field, uint32_t row) override { return table.text(field, row); }
    const Memtable& table;
  };
  return std::unique_ptr<TextReader>(std::make_unique<Reader>(*this));
}

std::optional<uint64_t> Memtable::text_size(uint32_t field, uint32_t row) const {
  const TextPlace* place = data_->text_of(field, row);
  return place == nullptr ? std::nullopt : std::optional<uint64_t>(place->size);
}

uint64_t Memtable::written_seq(uint32_t row) const { return data_->lives.at(row)->seq; }

bool Memtable::visible(uint32_t row, uint64_t seq) const { return data_->visible(*data_->lives.at(row), seq); }

Bitmap Memtable::visible_rows(uint64_t seq, uint32_t rows) const {
  VW_CHECK(rows <= row_count());
  Bitmap out(rows);
  data_->lives.for_each_block(rows, [&](uint32_t first, uint32_t count, const Life* lives) {
    for (uint32_t i = 0; i < count; ++i) {
      if (data_->visible(lives[i], seq)) out.set(first + i);
    }
    return true;
  });
  return out;
}

Bitmap Memtable::with_vector(uint32_t field, uint32_t rows) const {
  Bitmap out(rows);
  const VectorBlocks* blocks = data_->vectors_of(field);
  if (blocks == nullptr) return out;
  blocks->rows.for_each_block(blocks->count.load(std::memory_order_acquire),
                              [&](uint32_t, uint32_t count, const uint32_t* numbers) {
                                for (uint32_t i = 0; i < count; ++i) {
                                  if (numbers[i] >= rows) return false;  // newer than the reader; so is the rest
                                  out.set(numbers[i]);
                                }
                                return true;
                              });
  return out;
}

std::optional<uint32_t> Memtable::find(std::string_view id, uint64_t seq) const {
  uint32_t row = kNoRow;
  {
    std::shared_lock lock(data_->mutex);
    const auto newest = data_->ids.find(id);
    if (newest != data_->ids.end()) row = newest->second;
  }
  // The first version that is old enough decides. Every version before it was gone by then.
  while (row != kNoRow && data_->lives.at(row)->seq > seq) row = data_->records.at(row)->older;
  if (row == kNoRow || !visible(row, seq)) return std::nullopt;
  return row;
}

Result<VectorAnswer> Memtable::search_vector(const VectorQuery& query, const Bitmap& allowed) const {
  if (allowed.size() > row_count()) return invalid("the filter names rows that the memtable does not have");
  VectorAnswer answer;
  const VectorBlocks* blocks = data_->vectors_of(query.field);
  if (blocks == nullptr) return answer;
  if (query.vector.size() != blocks->dim) return invalid("the query has another dimension than the vector field");

  auto best = best_rows<VectorHit>(query.k, [this](const VectorHit& hit) { return id(hit.row); });
  Status status;
  const auto scan_block = [&](uint32_t first, uint32_t count, const float* values) {
    const uint32_t* rows = blocks->rows.at(first);
    Bitmap slots(count);
    for (uint32_t i = 0; i < count && rows[i] < allowed.size(); ++i) {
      if (allowed.test(rows[i])) slots.set(i);
    }
    const uint32_t matches = slots.count();
    if (matches == 0) return rows[count - 1] < allowed.size();
    if (query.should_stop && query.should_stop()) {
      answer.stopped = true;
      return false;
    }
    index::SearchOptions options;
    options.k = query.k;
    options.allowed = matches == count ? nullptr : &slots;
    options.tie_before = [&](uint32_t a, uint32_t b) { return id(rows[a]) < id(rows[b]); };
    const auto found = index::scan({values, count, blocks->dim, blocks->metric}, nullptr, query.vector, options);
    if (!found.ok()) {
      status = found.status();
      return false;
    }
    for (const index::Hit& hit : found->hits) {
      if (!best.add({rows[hit.slot], hit.score})) break;
    }
    return true;
  };
  blocks->values.for_each_block(blocks->count.load(std::memory_order_acquire), scan_block);
  if (!status.ok()) return status;
  answer.hits = best.take();
  return answer;
}

const filter::FieldIndex* Memtable::field_index(uint32_t) const { return nullptr; }

const text::Source* Memtable::text_source(uint32_t field) const {
  const auto words = data_->words.find(field);
  return words == data_->words.end() ? nullptr : &words->second;
}

std::shared_lock<std::shared_mutex> Memtable::text_lock() const { return std::shared_lock(data_->mutex); }

uint64_t Memtable::memory_bytes() const { return data_->memory.load(std::memory_order_relaxed); }

constexpr uint64_t kPlaceBytes = 32;    // the starts of an id and its metadata, and the table of ids
constexpr uint64_t kCodeRowBytes = 16;  // of a code, beside one byte for each number: its length and its error

uint64_t Memtable::build_bytes(const store::Schema& schema) const {
  const uint32_t rows = row_count();
  uint64_t id_bytes = 0;
  uint64_t metadata_bytes = 0;
  for (uint32_t row = 0; row < rows; ++row) {
    id_bytes += id(row).size();
    metadata_bytes += metadata(row).size();
  }
  uint64_t total = rows * (kPlaceBytes + kBuildRowBytes) + id_bytes + metadata_bytes;
  // While a segment opens, the stored form of one index is in memory too.
  uint64_t largest = most_index_bytes(rows, schema.fields.size(), metadata_bytes);
  total += largest;
  for (const store::VectorField& field : schema.vectors) {
    const VectorBlocks* blocks = data_->vectors_of(field.id);
    if (blocks == nullptr) continue;
    const uint64_t count = blocks->count.load(std::memory_order_acquire);
    const uint64_t codes = count * (field.dim + kCodeRowBytes);
    total += count * (field.dim * sizeof(float) + sizeof(uint32_t)) + codes;
    largest = std::max(largest, codes);
  }
  const auto lock = text_lock();
  for (const store::TextField& field : schema.texts) {
    const auto words = data_->words.find(field.id);
    if (words == data_->words.end()) continue;
    const uint64_t index = words->second.sealed_bytes();
    total += rows * (sizeof(uint64_t) + sizeof(uint32_t)) + index;
    largest = std::max(largest, index);
  }
  return total + largest;
}

}  // namespace vw
