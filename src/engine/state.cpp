#include "engine/state.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "base/check.h"
#include "base/plant.h"
#include "engine/catalog.h"
#include "engine/prepare.h"

namespace vw {
namespace {

// The time of a mark is never 0, because 0 means "no mark" in the manifest.
void note_mark(uint64_t& oldest_mark_ms, uint64_t time_ms) {
  if (oldest_mark_ms == 0) oldest_mark_ms = std::max<uint64_t>(time_ms, 1);
}

// A source that keeps its share of the budget as long as somebody uses it.
std::shared_ptr<const RowSource> source_of(const std::shared_ptr<Table>& table) { return {table, &table->rows}; }
std::shared_ptr<const RowSource> source_of(const LiveSegment& segment) {
  struct Parts {
    std::shared_ptr<Segment> file;
    std::shared_ptr<const Share> memory;
    std::shared_ptr<const Share> graph_memory;
  };
  const auto parts = std::make_shared<const Parts>(segment.file, segment.memory, segment.graph_memory);
  return {parts, parts->file.get()};
}

}  // namespace

// --- At open ---

void State::start(const store::Manifest& manifest) {
  seq_ = manifest.flushed_seq;
  next_collection_ = manifest.next_collection;
  for (const store::Schema& schema : manifest.schemas) {
    collections_[schema.collection].schema = std::make_shared<const store::Schema>(schema);
    names_[schema.name] = schema.collection;
    changed_[schema.collection] = schema.name;
  }
}

void State::add_segment(uint64_t collection, LiveSegment segment) { at(collection).segments.push_back(std::move(segment)); }

void State::count_totals() {
  for (auto& [number, collection] : collections_) {
    collection.totals = Totals::count(*collection.schema, sources(collection), seq_);
  }
}

Status State::check_logged_schema(const store::Schema& schema) const {
  const uint64_t seq = seq_ + 1;
  if (const Collection* known = find(schema.collection)) return check_logged_change(*known, schema);
  VW_TRY(check_next_schema(nullptr, schema, seq));
  // The committer gives these numbers one after the other, and each one that it takes is in the log.
  const bool next = schema.collection == next_collection_ || (schema.collection > next_collection_ && VW_PLANT("engine.any_new_collection_number"));
  if (!next) {
    return damaged("the log creates a collection with the number " + std::to_string(schema.collection) + ", expected " + std::to_string(next_collection_));
  }
  if (names_.contains(schema.name)) return damaged("the log creates the collection " + schema.name + ", which exists");
  return {};
}

// The same rules as for the request of a client. A wrong schema would be accepted here, and the next
// open would refuse the segments that were written with it.
Status State::check_logged_change(const Collection& known, const store::Schema& schema) const {
  VW_TRY(check_next_schema(known.schema.get(), schema, seq_ + 1));
  for (const store::IndexedField& field : schema.fields) {
    if (field.id < known.schema->next_field_id || VW_PLANT("engine.logged_field_without_a_look_at_the_rows")) continue;
    for (const RowSource* source : sources(known)) {
      const Status fits = check_values({field.name, type_of(field)}, *source, kNeverDeleted - 1);
      if (!fits.ok()) return damaged("the logged schema of " + schema.name + " does not fit its rows: " + fits.message());
    }
  }
  return {};
}

Result<Change> State::check_logged(Request request) const {
  Change change;
  if (const auto* schema = std::get_if<SetSchema>(&request)) {
    VW_TRY(check_logged_schema(schema->schema));
    change.request = std::move(request);
    return change;
  }
  const uint64_t number = std::visit([](const auto& r) -> uint64_t {
    if constexpr (requires { r.collection; }) return r.collection;
    return 0;
  }, request);
  const Collection* collection = find(number);
  if (collection == nullptr) return damaged("the log changes collection " + std::to_string(number) + ", which does not exist");
  if (const auto* removed = std::get_if<DeleteRows>(&request)) {
    for (const std::string& id : removed->ids) {
      if (const Status legal = check_id(id); !legal.ok()) return damaged("the log deletes a row with a bad id: " + legal.message());
    }
  }
  // A deleted row may be missing here: the manifest holds every mark that was known when it was
  // written, also marks of requests that are only in the log.
  if (VW_PLANT("engine.replayed_delete_must_find_its_row") && std::holds_alternative<DeleteRows>(request)) {
    for (const std::string& id : std::get<DeleteRows>(request).ids) {
      if (!locate(*collection, id).has_value()) return damaged("the log deletes the row " + id + ", which does not exist");
    }
  }
  if (auto* put = std::get_if<PutRows>(&request)) {
    change.words.resize(put->rows.size());
    std::vector<Status> faults(put->rows.size());
    shared_.pool.parallel_for(put->rows.size(), 16, [&](uint64_t begin, uint64_t end) {
      for (uint64_t i = begin; i < end; ++i) {
        auto row = prepare_stored(*collection->schema, std::move(put->rows[i]));
        faults[i] = row.status();
        if (!row.ok()) continue;
        put->rows[i] = std::move(row->stored);
        change.words[i] = std::move(row->words);
      }
    });
    for (const Status& fault : faults) VW_TRY(fault);
  }
  change.request = std::move(request);
  return change;
}

// --- Looking ---

const Collection* State::find(const std::string& name) const {
  const auto number = names_.find(name);
  return number == names_.end() ? nullptr : &collections_.at(number->second);
}

const Collection* State::find(uint64_t collection) const {
  const auto it = collections_.find(collection);
  return it == collections_.end() || it->second.dropped_at != 0 ? nullptr : &it->second;
}

std::vector<std::shared_ptr<const store::Schema>> State::schemas() const {
  std::vector<std::shared_ptr<const store::Schema>> out;
  for (const auto& [number, collection] : collections_) {
    if (collection.dropped_at == 0) out.push_back(collection.schema);
  }
  return out;
}

std::optional<State::Place> State::locate(const Collection& collection, std::string_view id) {
  const auto in_table = [&](const std::shared_ptr<Table>& table) -> std::optional<Place> {
    if (table == nullptr) return std::nullopt;
    const auto row = table->rows.find(id, kNeverDeleted - 1);
    if (!row.has_value()) return std::nullopt;
    return Place{&table->rows, *row, table.get(), 0};
  };
  if (auto place = in_table(collection.growing)) return place;
  for (const auto& table : collection.sealed) {
    if (auto place = in_table(table)) return place;
  }
  for (size_t i = 0; i < collection.segments.size(); ++i) {
    const Segment& segment = *collection.segments[i].file;
    const auto row = segment.find(id, kNeverDeleted - 1);
    if (row.has_value()) return Place{&segment, *row, nullptr, i};
  }
  return std::nullopt;
}

std::vector<const RowSource*> State::sources(const Collection& collection) {
  std::vector<const RowSource*> out;
  if (collection.growing != nullptr) out.push_back(&collection.growing->rows);
  for (const auto& table : collection.sealed) out.push_back(&table->rows);
  for (const LiveSegment& segment : collection.segments) out.push_back(segment.file.get());
  return out;
}

uint64_t State::growing_bytes() const {
  uint64_t total = 0;
  for (const auto& [number, collection] : collections_) {
    if (collection.growing != nullptr) total += collection.growing->rows.memory_bytes();
  }
  return total;
}

uint64_t State::bytes_for_flush() const {
  uint64_t total = 0;
  for (const auto& [number, collection] : collections_) {
    if (collection.growing != nullptr) total += collection.growing->memory.bytes.bytes();
    if (collection.dropped_at == 0 || VW_PLANT("engine.dropped_memory_not_counted")) continue;
    for (const LiveSegment& segment : collection.segments) {
      total += segment.memory->bytes.bytes() + (segment.graph_memory == nullptr ? 0 : segment.graph_memory->bytes.bytes());
    }
  }
  return total;
}

// --- Changing ---

Applied State::apply(Change change, uint64_t time_ms, Reservation memory) {
  ++seq_;
  if (auto* request = std::get_if<PutRows>(&change.request)) return put(*request, change.words, time_ms, std::move(memory));
  if (const auto* request = std::get_if<DeleteRows>(&change.request)) return remove(*request, time_ms);
  if (auto* request = std::get_if<SetSchema>(&change.request)) return set_schema(*request);
  return drop(std::get<DropCollection>(change.request));
}

Table& State::growing_table(Collection& collection) {
  if (collection.growing == nullptr) {
    collection.growing = std::make_shared<Table>(shared_.key, shared_.budget);
    for (const store::VectorField& field : collection.schema->vectors) {
      collection.growing->rows.set_metric(field.id, metric_of(field), field.dim);
    }
  }
  return *collection.growing;
}

Applied State::put(PutRows& request, std::vector<Words>& words, uint64_t time_ms, Reservation memory) {
  VW_CHECK(words.size() == request.rows.size());
  Collection& collection = at(request.collection);
  Applied applied;
  if (request.rows.empty()) return applied;
  Table& table = growing_table(collection);
  table.memory.bytes.merge(std::move(memory));
  for (size_t i = 0; i < request.rows.size(); ++i) {
    // The old version is marked first, with the seq of this request. A snapshot then sees exactly
    // one of the two.
    if (const auto old = locate(collection, request.rows[i].id)) {
      remove_row(collection, *old, time_ms);
      ++applied.replaced;
    } else {
      ++applied.inserted;
    }
    const uint32_t row = table.rows.add({std::move(request.rows[i]), std::move(words[i])}, seq_);
    collection.totals.add(*collection.schema, table.rows, row);
  }
  changed_[request.collection] = collection.schema->name;
  return applied;
}

void State::remove_row(Collection& collection, const Place& place, uint64_t time_ms) {
  collection.totals.remove(*collection.schema, *place.source, place.row);
  if (place.table != nullptr) {
    place.table->rows.mark(place.row, seq_);
    note_mark(place.table->oldest_mark_ms, time_ms);
  } else {
    LiveSegment& segment = collection.segments[place.segment];
    segment.file->mark(place.row, seq_);
    note_mark(segment.entry.oldest_mark_ms, time_ms);
  }
}

Applied State::remove(const DeleteRows& request, uint64_t time_ms) {
  Collection& collection = at(request.collection);
  Applied applied;
  for (const std::string& id : request.ids) {
    const auto place = locate(collection, id);
    if (!place.has_value()) continue;  // only in a replay, see check_logged()
    remove_row(collection, *place, time_ms);
    ++applied.deleted;
  }
  changed_[request.collection] = collection.schema->name;
  return applied;
}

Applied State::set_schema(SetSchema& request) {
  const uint64_t number = request.schema.collection;
  Collection& collection = collections_[number];
  Applied applied;
  if (collection.schema != nullptr) {
    for (const store::VectorField& field : collection.schema->vectors) {
      if (find_vector(request.schema, field.id) != nullptr) continue;
      collection.totals.forget(field.id);
      applied.dropped = true;
    }
  }
  collection.schema = std::make_shared<const store::Schema>(std::move(request.schema));
  if (collection.growing != nullptr) {
    for (const store::VectorField& field : collection.schema->vectors) {
      collection.growing->rows.set_metric(field.id, metric_of(field), field.dim);
    }
  }
  names_[collection.schema->name] = number;
  next_collection_ = std::max(next_collection_, number + 1);
  changed_[number] = collection.schema->name;
  return applied;
}

Applied State::drop(const DropCollection& request) {
  Collection& collection = at(request.collection);
  collection.dropped_at = seq_;
  collection.growing = nullptr;
  names_.erase(collection.schema->name);
  changed_[request.collection] = collection.schema->name;
  Applied applied;
  applied.dropped = true;
  return applied;
}

std::shared_ptr<const SealedSet> State::seal(uint64_t next_log, uint64_t first_group) {
  auto sealed = std::make_shared<SealedSet>();
  sealed->seq = seq_;
  sealed->next_collection = next_collection_;
  sealed->next_log = next_log;
  sealed->first_group = first_group;
  sealed->schemas = schemas();
  for (auto& [number, collection] : collections_) {
    if (collection.growing == nullptr) continue;
    const std::shared_ptr<Table> table = std::exchange(collection.growing, nullptr);
    table->oldest_mark_ms = 0;  // rows that are marked already do not reach the segment
    // Its real size is known now, and it is below the sum that was reserved row by row.
    table->memory.bytes = shared_.budget->force(table->rows.memory_bytes());
    collection.sealed.insert(collection.sealed.begin(), table);
    sealed->tables[number] = table;
  }
  return sealed;
}

void State::copy_new_marks(FlushResult& flush) {
  if (VW_PLANT("engine.flush_loses_new_marks")) return;
  for (FlushPart& part : flush.parts) {
    for (uint32_t i = 0; i < part.rows.size(); ++i) {
      const uint64_t deleted = part.table->rows.deleted_seq(part.rows[i]);
      if (deleted == kNeverDeleted || part.segment.file->deleted_seq(i) != kNeverDeleted) continue;
      part.segment.file->mark(i, deleted);
      part.segment.entry.oldest_mark_ms = part.table->oldest_mark_ms;
    }
  }
}

void State::copy_new_marks(RewriteResult& rewrite) {
  if (!rewrite.segment.has_value() || VW_PLANT("engine.merge_loses_new_marks")) return;
  LiveSegment& to = *rewrite.segment;
  uint32_t next = 0;
  for (size_t i = 0; i < rewrite.rows.size(); ++i) {
    const Segment& from = *rewrite.work.sources[i].file;
    for (const uint32_t row : rewrite.rows[i]) {
      const uint32_t at = next++;
      const uint64_t deleted = from.deleted_seq(row);
      if (deleted == kNeverDeleted || to.file->deleted_seq(at) != kNeverDeleted) continue;
      to.file->mark(at, deleted);
      // The old segment knows only its oldest mark, which can be a row that is gone now.
      note_mark(to.entry.oldest_mark_ms, rewrite.work.started_ms);
    }
  }
}

void State::bring_mark_times_back(uint64_t now_ms) {
  for (auto& [number, collection] : collections_) {
    for (LiveSegment& segment : collection.segments) {
      if (segment.entry.oldest_mark_ms > now_ms) segment.entry.oldest_mark_ms = std::max<uint64_t>(now_ms, 1);
    }
  }
}

std::pair<const Collection*, size_t> State::find_segment(uint64_t number) const {
  for (const auto& [name, collection] : collections_) {
    for (size_t i = 0; i < collection.segments.size(); ++i) {
      if (collection.segments[i].entry.number == number) return {&collection, i};
    }
  }
  return {nullptr, 0};
}

store::SegmentEntry State::entry_with_marks(const LiveSegment& segment) {
  store::SegmentEntry entry = segment.entry;
  entry.marks = segment.file->marked_rows();
  return entry;
}

std::vector<store::SegmentEntry> State::entries(uint64_t flushed_seq) const {
  std::vector<store::SegmentEntry> out;
  for (const auto& [number, collection] : collections_) {
    const bool gone = collection.dropped_at != 0 && collection.dropped_at <= flushed_seq && !VW_PLANT("engine.dropped_segments_stay");
    if (gone) continue;
    for (const LiveSegment& segment : collection.segments) out.push_back(entry_with_marks(segment));
  }
  return out;
}

std::vector<LiveSegment> State::install(FlushResult flush) {
  for (const auto& [number, table] : flush.sealed->tables) {
    // It still exists: only the flush behind its drop forgets a collection, and flushes keep their order.
    Collection& collection = at(number);
    std::erase(collection.sealed, table);
    if (collection.dropped_at == 0) changed_[number] = collection.schema->name;
  }
  for (FlushPart& part : flush.parts) at(part.collection).segments.push_back(std::move(part.segment));
  std::vector<LiveSegment> gone;
  for (auto it = collections_.begin(); it != collections_.end();) {
    Collection& collection = it->second;
    if (collection.dropped_at == 0 || collection.dropped_at > flush.sealed->seq) {
      ++it;
      continue;
    }
    std::ranges::move(collection.segments, std::back_inserter(gone));
    it = collections_.erase(it);
  }
  return gone;
}

std::vector<LiveSegment> State::install(RewriteResult rewrite) {
  Collection& collection = at(rewrite.work.schema->collection);
  for (const LiveSegment& source : rewrite.work.sources) {
    std::erase_if(collection.segments, [&](const LiveSegment& s) { return s.entry.number == source.entry.number; });
  }
  if (rewrite.segment.has_value()) collection.segments.push_back(*std::move(rewrite.segment));
  if (collection.dropped_at == 0) changed_[collection.schema->collection] = collection.schema->name;
  return std::move(rewrite.work.sources);
}

void State::install(GraphResult graph) {
  Collection& collection = at(graph.segment.entry.collection);
  LiveSegment& place = *std::ranges::find(collection.segments, graph.segment.entry.number, [](const LiveSegment& s) { return s.entry.number; });
  graph.segment.entry.oldest_mark_ms = place.entry.oldest_mark_ms;  // marks can have come during the build
  place = std::move(graph.segment);
  if (collection.dropped_at == 0) changed_[collection.schema->collection] = collection.schema->name;
}

std::shared_ptr<const Published> State::publish() {
  auto next = std::make_shared<Published>(*published_);
  next->snapshot.seq = seq_;
  for (const auto& [number, name] : changed_) {
    // A name can be used again by a new collection, so the name decides and not the number.
    next->snapshot.collections.erase(name);
    next->segments.erase(name);
  }
  for (const auto& [number, name] : changed_) {
    const Collection* collection = find(name);
    if (collection == nullptr || next->snapshot.collections.contains(name)) continue;
    auto view = std::make_shared<CollectionView>();
    view->schema = collection->schema;
    view->totals = collection->totals;
    if (collection->growing != nullptr) view->sources.push_back(source_of(collection->growing));
    for (const auto& table : collection->sealed) view->sources.push_back(source_of(table));
    SegmentNumbers& numbers = next->segments[name];
    for (const LiveSegment& segment : collection->segments) {
      view->sources.push_back(source_of(segment));
      ++numbers.segments;
      numbers.deleted_rows += segment.file->marked_count();
      for (const auto& [field, file] : segment.file->graph_files()) {
        ++numbers.graphs;
        numbers.untrusted_graphs += segment.file->graph_trusted(field) ? 0 : 1;
      }
    }
    next->snapshot.collections[name] = std::move(view);
  }
  changed_.clear();
  published_ = std::move(next);
  return published_;
}

}  // namespace vw
