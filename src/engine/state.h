// Everything that is in the database now: collections, memtables, segments, marks and totals.
// Promise: apply() is the only way to change rows and schemas. The committer and the recovery
// both use it, so a replayed request does exactly what it did the first time.
// Design: docs/DESIGN.md sections 4, 6 and 8.
//
// Only the committer uses this class. A search never sees it: it gets a snapshot from publish().
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "base/status.h"
#include "engine/memtable.h"
#include "engine/request.h"
#include "engine/segment.h"
#include "engine/shared.h"
#include "engine/snapshot.h"
#include "store/manifest.h"

namespace vw {

using Words = std::map<uint32_t, text::Counted>;  // text field -> words

// A request in the form of the log, with the words of its rows already counted.
struct Change {
  Request request;
  std::vector<Words> words;  // for PutRows: one for each row
};

struct Applied {
  uint64_t inserted = 0;
  uint64_t replaced = 0;
  uint64_t deleted = 0;
  bool dropped = false;  // a collection or a vector field
  bool removes() const { return replaced > 0 || deleted > 0 || dropped; }
};

// A part of the memory budget. It goes back when the last snapshot lets go of the memtable or the
// segment that it belongs to.
struct Share {
  std::shared_ptr<MemoryBudget> budget;  // before `bytes`, which gives itself back to it
  Reservation bytes;
};
struct Table {
  Table(const HashKey& key, std::shared_ptr<MemoryBudget> budget) : rows(key), memory{std::move(budget), {}} {}
  Memtable rows;
  Share memory;
  uint64_t oldest_mark_ms = 0;  // of the marks that came after the seal
};
struct LiveSegment {
  std::shared_ptr<Segment> file;
  std::shared_ptr<const Share> memory;
  std::shared_ptr<const Share> graph_memory;  // of graphs that were built after the segment; may be null
  store::SegmentEntry entry;  // without the marks; entries() adds them
};

struct Collection {
  std::shared_ptr<const store::Schema> schema;
  Totals totals;
  std::shared_ptr<Table> growing;              // null: no new row since the last seal
  std::vector<std::shared_ptr<Table>> sealed;  // from new to old; they wait for their flush
  std::vector<LiveSegment> segments;
  uint64_t dropped_at = 0;  // seq; 0: it exists. The next flush removes its files
};

// All memtables that were sealed at one moment. The flush worker reads it, and nobody changes it.
// (Marks still arrive in its rows. They have a higher seq.)
struct SealedSet {
  uint64_t seq = 0;  // every request up to this one is in the segments and in these memtables
  uint64_t next_collection = 1;
  std::vector<std::shared_ptr<const store::Schema>> schemas;  // as they were at `seq`
  std::map<uint64_t, std::shared_ptr<Table>> tables;          // by collection number
  uint64_t next_log = 0;     // the log that holds the requests after `seq`
  uint64_t first_group = 0;  // of that log
};

// The new segments of a flush.
struct FlushPart {
  uint64_t collection = 0;
  std::shared_ptr<Table> table;
  std::vector<uint32_t> rows;  // row i of the segment was row rows[i] of the table
  LiveSegment segment;
};
struct FlushResult {
  std::shared_ptr<const SealedSet> sealed;
  std::vector<FlushPart> parts;
};

// Joins the sources without their marked rows. One source: a rewrite.
struct Rewrite {
  std::shared_ptr<const store::Schema> schema;  // as it was at `seq`
  uint64_t seq = 0;
  uint64_t started_ms = 0;  // wall clock; every mark that is missing in the result is younger
  std::vector<LiveSegment> sources;
  bool must_go = false;     // a purge or the purge age wants it, so it does not wait for memory
};
struct RewriteResult {
  Rewrite work;
  // Row i of the new segment is entry i of all these lists, one behind the other.
  std::vector<std::vector<uint32_t>> rows;  // for each source
  std::optional<LiveSegment> segment;       // empty: no row was left, and there is no file
};

// A new graph for one vector field of a segment.
struct GraphBuild {
  LiveSegment segment;
  uint32_t field = 0;
};
struct GraphResult {
  GraphBuild work;
  uint64_t number = 0;  // of the file
  LiveSegment segment;  // the same rows and marks, with the graph
};

// What the merge queue holds: one of these at a time.
using Job = std::variant<Rewrite, GraphBuild>;
using JobResult = std::variant<RewriteResult, GraphResult>;

struct SegmentNumbers {
  uint64_t segments = 0;
  uint64_t deleted_rows = 0;
  uint64_t graphs = 0;
  uint64_t untrusted_graphs = 0;
};
// What the other threads see. It never changes.
struct Published {
  Snapshot snapshot;
  std::map<std::string, SegmentNumbers> segments;  // by collection name
};

class State {
 public:
  explicit State(Shared& shared) : shared_(shared) {}

  // --- At open. ---
  void start(const store::Manifest& manifest);           // schemas and numbers
  void add_segment(uint64_t collection, LiveSegment segment);
  void count_totals();                                   // after the last add_segment()
  // Checks a request from the log against the state now. Every fault is kDamaged.
  Result<Change> check_logged(Request request) const;

  // --- Looking. ---
  uint64_t seq() const { return seq_; }
  uint64_t next_collection() const { return next_collection_; }
  size_t collection_count() const { return names_.size(); }
  const Collection* find(const std::string& name) const;  // null: it does not exist
  const Collection* find(uint64_t collection) const;      // null also after a drop
  std::vector<std::shared_ptr<const store::Schema>> schemas() const;  // of the collections that exist
  // The place of a row that is visible now.
  struct Place {
    const RowSource* source = nullptr;
    uint32_t row = 0;
    Table* table = nullptr;  // null: it is in a segment
    size_t segment = 0;      // the position in Collection::segments
  };
  static std::optional<Place> locate(const Collection& collection, std::string_view id);
  static std::vector<const RowSource*> sources(const Collection& collection);
  uint64_t growing_bytes() const;  // the size of the memtable
  // What the next flush can give back to the memory budget: the shares of the memtable, which are
  // larger than its size, and the segments of dropped collections.
  uint64_t bytes_for_flush() const;
  const std::map<uint64_t, Collection>& collections() const { return collections_; }  // also dropped ones
  // The collection of this segment, and its position there. Null: it is gone.
  std::pair<const Collection*, size_t> find_segment(uint64_t number) const;

  // --- Changing. ---
  // Applies the request with the next seq. It must fit: the committer checked it before the log,
  // the recovery with check_logged(). `memory` belongs to the rows of a put.
  Applied apply(Change change, uint64_t time_ms, Reservation memory);
  // Ends the memtable. Later rows go into new ones.
  std::shared_ptr<const SealedSet> seal(uint64_t next_log, uint64_t first_group);
  // Marks that arrived in the memtables since the seal, or in the old segments since the start of
  // the rewrite. It may run again after a failed publish.
  static void copy_new_marks(FlushResult& flush);
  static void copy_new_marks(RewriteResult& rewrite);
  // A mark from the future starts to age now. Somebody has set the wall clock back, and its age
  // could take years.
  void bring_mark_times_back(uint64_t now_ms);
  // The segments for a manifest with this flushed_seq, with all marks that are known now.
  std::vector<store::SegmentEntry> entries(uint64_t flushed_seq) const;
  static store::SegmentEntry entry_with_marks(const LiveSegment& segment);
  // Puts the segments in the place of their memtables, and forgets collections that were dropped
  // up to the seq of the flush. Returns the segments that left.
  std::vector<LiveSegment> install(FlushResult flush);
  // Puts the new segment in the place of the old ones, and returns those.
  std::vector<LiveSegment> install(RewriteResult rewrite);
  // Puts the segment with the graph in the place of the same segment without it.
  void install(GraphResult graph);

  // A new view for the other threads. Collections without a change are shared with the last one.
  std::shared_ptr<const Published> publish();

 private:
  Collection& at(uint64_t collection) { return collections_.at(collection); }
  Applied put(PutRows& request, std::vector<Words>& words, uint64_t time_ms, Reservation memory);
  Applied remove(const DeleteRows& request, uint64_t time_ms);
  Applied set_schema(SetSchema& request);
  Applied drop(const DropCollection& request);
  Table& growing_table(Collection& collection);
  void remove_row(Collection& collection, const Place& place, uint64_t time_ms);
  Status check_logged_schema(const store::Schema& schema) const;
  Status check_logged_change(const Collection& known, const store::Schema& schema) const;

  Shared& shared_;
  uint64_t seq_ = 0;
  uint64_t next_collection_ = 1;
  std::map<uint64_t, Collection> collections_;  // dropped ones stay until their flush
  std::map<std::string, uint64_t> names_;       // of the collections that exist
  std::map<uint64_t, std::string> changed_;     // collection -> name; since the last publish()
  std::shared_ptr<const Published> published_ = std::make_shared<Published>();
};

}  // namespace vw
