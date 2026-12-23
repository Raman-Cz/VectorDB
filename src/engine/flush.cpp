#include "engine/flush.h"

#include <algorithm>
#include <utility>

#include "base/plant.h"
#include "engine/no_throw.h"
#include "engine/picked_content.h"

namespace vw {

Status delete_unused(Shared& shared) {
  if (shared.health.read_only()) return shared.health.error();
  bool tried = false;
  for (const std::string& name : shared.unused.free_names(*shared.held)) {
    if (shared.health.read_only()) return shared.health.error();  // a worker can end the writing
    tried = true;
    const Status removed = shared.env.fs.remove(join_path(shared.folder, name));
    const bool gone = removed.ok() || removed.code() == Code::kNotFound;
    if (!gone) VW_PROBE("engine.delete_refused");
    if (gone || VW_PLANT("engine.refused_delete_forgotten")) shared.unused.forget(name);
  }
  if (!tried) return {};
  // Some file systems give the space back only after this.
  Status synced = in_change([&] { return shared.env.fs.sync_folder(shared.folder); });
  if (!synced.ok()) shared.health.stop_writing(synced);
  return synced;
}

namespace {

std::string segment_name(uint64_t number) { return store::file_name(store::FileKind::kSegment, number); }

void give_up(Shared& shared, uint64_t segment) {
  if (VW_PLANT("engine.purge_misses_a_failed_file")) return;  // planted together with the file check
  if (!VW_PLANT("engine.failed_file_stays")) shared.unused.add(segment_name(segment));
}

Result<LiveSegment> write_and_open(Shared& shared, const store::Schema& schema, uint64_t number, const std::vector<Pick>& picks, bool& begun) {
  const auto stop = [&](const Status& status) {
    shared.health.stop_writing(status);
    return status;
  };
  PickedContent content(schema, picks, shared.pool);
  VW_TRY(content.prepare().with_context("build a segment"));
  LiveSegment out;
  out.entry.number = number;
  out.entry.collection = schema.collection;
  out.entry.row_count = content.row_count();
  if (shared.health.read_only()) return shared.health.error();
  begun = true;
  auto created = shared.env.fs.create(join_path(shared.folder, segment_name(number)));
  const auto written = created.ok() ? store::write_segment(std::move(created).value(), shared.database_id, number, shared.key, content)
                                    : Result<uint64_t>(created.status());
  if (!content.source_error().ok()) {  // the old rows are damaged or cannot be read, and the disk takes writes
    return VW_PLANT("engine.failed_read_ends_writing") ? stop(content.source_error()) : content.source_error().with_context("build a segment");
  }
  if (written.status().code() == Code::kResourceExhausted) {
    VW_PROBE("engine.flush_disk_full");
    return written.status();
  }
  if (!written.ok()) return stop(written.status());
  out.entry.bytes = written.value();
  auto file = Segment::open(shared.env.fs, shared.folder, shared.database_id, out.entry, schema, shared.key);
  if (!file.ok()) {  // only a read has failed, so the file can go
    return VW_PLANT("engine.failed_read_ends_writing") ? stop(file.status()) : file.status().with_context("read a new segment again");
  }
  out.file = std::move(file).value();
  out.memory = std::make_shared<const Share>(Share{shared.budget, shared.budget->force(out.file->memory_bytes())});
  return out;
}

}  // namespace

Result<LiveSegment> write_new_segment(Shared& shared, const store::Schema& schema, uint64_t number, const std::vector<Pick>& picks) {
  bool begun = false;
  auto segment = no_throw([&] { return write_and_open(shared, schema, number, picks, begun); });
  // After a failed write or sync nothing may be deleted any more.
  if (!segment.ok() && begun && !shared.health.read_only()) give_up(shared, number);
  return segment;
}

void leave_flush(Shared& shared, const FlushResult& flush) {
  for (const FlushPart& part : flush.parts) shared.in_flush.release(segment_name(part.segment.entry.number));
}

void discard(Shared& shared, const FlushResult& flush) {
  for (const FlushPart& part : flush.parts) give_up(shared, part.segment.entry.number);
  leave_flush(shared, flush);
}

namespace {

// Every part in `out` is complete, also after an error.
Status build_parts(Shared& shared, FlushResult& out) {
  for (const auto& [number, table] : out.sealed->tables) {
    const auto schema = std::ranges::find(out.sealed->schemas, number, [](const auto& s) { return s->collection; });
    // Rows that were deleted or replaced before the seal end here. Marks that come later do not
    // count: the committer copies them when it publishes.
    std::vector<uint32_t> rows;
    table->rows.visible_rows(out.sealed->seq, table->rows.row_count()).for_each([&](uint32_t row) { rows.push_back(row); });
    const size_t step = std::max<size_t>(shared.options.max_segment_rows, 1);
    for (size_t begin = 0; begin < rows.size(); begin += step) {
      const size_t end = std::min(begin + step, rows.size());
      FlushPart& part = out.parts.emplace_back();
      part.collection = number;
      part.table = table;
      part.rows.assign(rows.begin() + static_cast<std::ptrdiff_t>(begin), rows.begin() + static_cast<std::ptrdiff_t>(end));
      const std::vector<Pick> picks = {{&table->rows, part.rows}};
      // A flush gives memory back later, so it never waits for memory. But everybody else must know.
      const uint64_t memory = VW_PLANT("engine.flush_memory_not_counted") ? 0 : build_memory(table->rows, part.rows.size(), **schema);
      const Reservation work = shared.budget->force(memory);
      const uint64_t file = shared.take_file_number();
      const std::string name = segment_name(file);
      shared.in_flush.add({name});  // before the file exists: a purge can look at any moment
      auto segment = write_new_segment(shared, **schema, file, picks);
      if (!segment.ok()) {
        shared.in_flush.release(name);
        return copy_of(segment.status());
      }
      part.segment = std::move(segment).value();
    }
  }
  return {};
}

}  // namespace

Result<FlushResult> build_flush(Shared& shared, std::shared_ptr<const SealedSet> sealed) {
  FlushResult out;
  out.sealed = std::move(sealed);
  Status built = no_throw([&] { return build_parts(shared, out); });
  if (built.ok()) return out;
  // The last part has no segment if it failed.
  if (!out.parts.empty() && out.parts.back().segment.file == nullptr) out.parts.pop_back();
  discard(shared, out);
  return built;
}

}  // namespace vw
