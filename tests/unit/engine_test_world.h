// Plays a history into memtables and segments, step by step as DESIGN.md sections 4 and 8 say, and
// writes the same history into the reference. It stands for the committer and the workers, which are
// not a part of these tests.
#pragma once

#include <algorithm>
#include <memory>

#include "engine/segment.h"
#include "engine_test_content.h"
#include "engine_test_reference.h"
#include "fs/sim_fs.h"

namespace vw::test {

inline constexpr store::Id16 kDatabase = {7, 7, 7};

// The one collection of these tests: vector fields 1 (cosine, 4 numbers) and 2 (l2, 2 numbers), text
// fields 3 and 4, and two declared metadata fields.
inline store::Schema test_schema() {
  store::Schema schema;
  schema.collection = 5;
  schema.name = "docs";
  schema.next_field_id = 7;
  schema.default_vector = 1;
  schema.vectors = {vector_field(1, "v1", 4, Metric::kCosine), vector_field(2, "v2", 2, Metric::kL2)};
  schema.texts = {{3, "body"}, {4, "title"}};
  schema.fields = {indexed_field(5, "tenant", filter::FieldType::kString), indexed_field(6, "year", filter::FieldType::kInt)};
  return schema;
}

inline store::SegmentEntry write_content(Fs& fs, uint64_t number, uint64_t collection, const store::SegmentContent& content) {
  const uint64_t bytes = must(store::write_segment(fs, "db", kDatabase, number, kKey, content));
  store::SegmentEntry entry;
  entry.number = number;
  entry.collection = collection;
  entry.row_count = static_cast<uint32_t>(content.ids.size());
  entry.bytes = bytes;
  return entry;
}

class World {
 public:
  explicit World(store::Schema schema) : schema_(std::move(schema)) {
    REQUIRE_OK(fs_.create_folder("db"));
    publish();
  }

  Reference reference;
  const store::Schema& schema() const { return schema_; }
  uint64_t seq() const { return seq_; }
  std::shared_ptr<const Snapshot> snapshot() const { return snapshot_; }
  const CollectionView& view() const { return *snapshot_->collections.at("docs"); }
  size_t memtables() const { return tables_.size(); }
  size_t segments() const { return segments_.size(); }
  Segment& segment(size_t i) { return *segments_.at(i); }
  SimFs& fs() { return fs_; }

  // --- Requests ---
  void put(const std::vector<TestRow>& rows) {
    ++seq_;
    for (const TestRow& row : rows) {
      drop_old(row.id);
      if (!active_) open_table();
      Memtable& table = *tables_.front();
      totals_.add(schema_, table, table.add(prepared(row), seq_));
      reference.versions.push_back({row, seq_, kNeverDeleted});
    }
    publish();
  }
  void remove(const std::vector<std::string>& ids) {
    ++seq_;
    for (const std::string& id : ids) drop_old(id);
    publish();
  }
  // `schema` must keep the numbers of all fields that stay.
  void change_schema(const store::Schema& schema) {
    ++seq_;
    const auto keeps = [](const auto& fields, uint32_t id) { return std::ranges::any_of(fields, [&](const auto& f) { return f.id == id; }); };
    for (const auto& field : schema_.vectors) {
      if (!keeps(schema.vectors, field.id)) totals_.forget(field.id);
    }
    schema_ = schema;
    if (active_) set_metrics(*tables_.front(), schema_);
    publish();
  }

  // --- Flush. More requests can come between the two halves. ---
  void flush_build() {
    if (tables_.empty() || flush_) return;
    if (tables_.size() == 1) active_ = false;  // sealed; the next put starts a new table
    const std::shared_ptr<Memtable> table = tables_.back();
    flush_ = New{{{table, table->visible_rows(seq_, table->row_count())}}, 0, schema_, nullptr};
    write(*flush_);
  }
  void flush_publish() {
    if (!flush_) return;
    tables_.pop_back();
    install(*flush_);
    flush_.reset();
    publish();
  }
  void flush() {
    flush_build();
    flush_publish();
  }

  // --- Merge of the segments from `first` on. ---
  void merge_build(size_t first, size_t count) {
    if (merge_ || first + count > segments_.size() || count == 0) return;
    merge_ = New{{}, first, schema_, nullptr};
    for (size_t i = first; i < first + count; ++i) {
      merge_->from.emplace_back(segments_[i], segments_[i]->visible_rows(seq_, segments_[i]->row_count()));
    }
    write(*merge_);
  }
  void merge_publish() {
    if (!merge_) return;
    const auto first = segments_.begin() + static_cast<std::ptrdiff_t>(merge_->at);
    segments_.erase(first, first + static_cast<std::ptrdiff_t>(merge_->from.size()));
    install(*merge_);
    merge_.reset();
    publish();
  }

  // Opens every segment again, as after a restart: only the row numbers of the marks are left.
  void reopen_segments() {
    if (flush_ || merge_) return;
    for (auto& segment : segments_) {
      store::SegmentEntry entry = entries_.at(segment->number());
      entry.marks = segment->marked_rows();
      segment = must(Segment::open(fs_, "db", kDatabase, entry, schema_, kKey));
      for (const uint32_t row : entry.marks) REQUIRE(segment->deleted_seq(row) == 0);
    }
    ++seq_;  // older snapshots do not exist after a restart
    publish();
  }

  // The totals of the last snapshot, counted again from the rows.
  Totals counted() const {
    std::vector<const RowSource*> sources;
    for (const auto& source : view().sources) sources.push_back(source.get());
    return Totals::count(schema_, sources, seq_);
  }

 private:
  using From = std::pair<std::shared_ptr<const RowSource>, Bitmap>;
  struct New {
    std::vector<From> from;
    size_t at;  // position in segments_
    store::Schema schema;
    std::shared_ptr<Segment> segment;
  };

  void open_table() {
    tables_.insert(tables_.begin(), std::make_shared<Memtable>(kKey));
    set_metrics(*tables_.front(), schema_);
    active_ = true;
  }
  void drop_old(const std::string& id) {
    for (const auto& table : tables_) {
      if (const auto row = table->find(id, seq_)) {
        table->mark(*row, seq_);
        totals_.remove(schema_, *table, *row);
      }
    }
    for (const auto& segment : segments_) {
      if (const auto row = segment->find(id, seq_)) {
        segment->mark(*row, seq_);
        totals_.remove(schema_, *segment, *row);
      }
    }
    for (Version& v : reference.versions) {
      if (v.row.id == id && v.deleted == kNeverDeleted) v.deleted = seq_;
    }
  }
  void write(New& work) {
    std::vector<Pick> picks;
    for (const auto& [source, rows] : work.from) picks.push_back({source.get(), rows_in(rows)});
    const uint64_t number = next_file_++;
    entries_[number] = write_content(fs_, number, schema_.collection, must(build_content(work.schema, picks, kKey, pool_)));
    work.segment = must(Segment::open(fs_, "db", kDatabase, entries_[number], work.schema, kKey));
  }
  // Copies the marks that came after the build started.
  void install(New& work) {
    uint32_t row = 0;
    for (const auto& [source, rows] : work.from) {
      rows.for_each([&](uint32_t old) {
        const auto* table = dynamic_cast<const Memtable*>(source.get());
        const uint64_t gone = table != nullptr ? table->deleted_seq(old) : dynamic_cast<const Segment&>(*source).deleted_seq(old);
        if (gone != kNeverDeleted) work.segment->mark(row, gone);
        ++row;
      });
    }
    segments_.insert(segments_.begin() + static_cast<std::ptrdiff_t>(std::min(work.at, segments_.size())), work.segment);
    if (merge_ && &work != &*merge_ && merge_->at >= work.at) ++merge_->at;  // a flush adds its segment in front
  }
  void publish() {
    auto view = std::make_shared<CollectionView>();
    view->schema = std::make_shared<store::Schema>(schema_);
    view->totals = totals_;
    for (const auto& table : tables_) view->sources.push_back(table);
    for (const auto& segment : segments_) view->sources.push_back(segment);
    auto next = std::make_shared<Snapshot>();
    next->seq = seq_;
    next->collections["docs"] = view;
    snapshot_ = next;
  }

  SimFs fs_{1};
  ThreadPool pool_{0};
  store::Schema schema_;
  uint64_t seq_ = 0;
  uint64_t next_file_ = 1;
  Totals totals_;
  std::vector<std::shared_ptr<Memtable>> tables_;    // the newest first
  bool active_ = false;                              // the newest table takes rows; it is not sealed
  std::vector<std::shared_ptr<Segment>> segments_;
  std::map<uint64_t, store::SegmentEntry> entries_;  // by file number, without marks
  std::optional<New> flush_;
  std::optional<New> merge_;
  std::shared_ptr<const Snapshot> snapshot_;
};

}  // namespace vw::test
