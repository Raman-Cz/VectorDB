#include "engine/flush.h"

#include <algorithm>
#include <utility>

#include "base/plant.h"

namespace vw {

Status delete_unused(Shared& shared) {
  if (shared.health.read_only()) return shared.health.error();
  bool tried = false;
  for (std::string& name : shared.unused.take()) {
    if (shared.health.read_only()) return shared.health.error();  // a worker can end the writing
    if (shared.held->contains(name) && !VW_PLANT("engine.hold_ignored")) {
      shared.unused.add(std::move(name));
      continue;
    }
    tried = true;
    const Status removed = shared.env.fs.remove(join_path(shared.folder, name));
    if (removed.ok() || removed.code() == Code::kNotFound) continue;
    VW_PROBE("engine.delete_refused");
    if (!VW_PLANT("engine.refused_delete_forgotten")) shared.unused.add(std::move(name));
  }
  if (!tried) return {};
  // Some file systems give the space back only after this.
  const Status synced = shared.env.fs.sync_folder(shared.folder);
  if (!synced.ok()) shared.health.stop_writing(synced);
  return synced;
}

namespace {

std::string segment_name(uint64_t number) { return store::file_name(store::FileKind::kSegment, number); }

void give_up(Shared& shared, uint64_t segment) {
  if (VW_PLANT("engine.purge_misses_a_failed_file")) return;  // planted together with the file check
  if (!VW_PLANT("engine.failed_file_stays")) shared.unused.add(segment_name(segment));
}

}  // namespace

Result<LiveSegment> write_new_segment(Shared& shared, const store::Schema& schema, uint64_t number, const std::vector<Pick>& picks) {
  const auto stop = [&](const Status& status) {
    shared.health.stop_writing(status);
    return status;
  };
  auto content = build_content(schema, picks, shared.key, shared.pool);
  if (!content.ok()) return content.status().with_context("build a segment");
  LiveSegment out;
  out.entry.number = number;
  out.entry.collection = schema.collection;
  out.entry.row_count = static_cast<uint32_t>(content->ids.size());
  if (shared.health.read_only()) return shared.health.error();
  const auto written = store::write_segment(shared.env.fs, shared.folder, shared.database_id, number, shared.key, content.value());
  content = Status(Code::kInternal, "written");  // open() makes a second copy, so the first one goes now
  if (written.status().code() == Code::kResourceExhausted) {
    VW_PROBE("engine.flush_disk_full");
    give_up(shared, number);
    return written.status();
  }
  if (!written.ok()) return stop(written.status());
  out.entry.bytes = written.value();
  auto file = Segment::open(shared.env.fs, shared.folder, shared.database_id, out.entry, schema, shared.key);
  if (!file.ok()) {  // only a read has failed, so the file can go
    give_up(shared, number);
    return VW_PLANT("engine.failed_read_ends_writing") ? stop(file.status()) : file.status().with_context("read a new segment again");
  }
  out.file = std::move(file).value();
  out.memory = std::make_shared<const Share>(Share{shared.budget, shared.budget->force(out.file->memory_bytes())});
  return out;
}

void leave_flush(Shared& shared, const FlushResult& flush) {
  for (const FlushPart& part : flush.parts) shared.in_flush.release({segment_name(part.segment.entry.number)});
}

void discard(Shared& shared, const FlushResult& flush) {
  for (const FlushPart& part : flush.parts) give_up(shared, part.segment.entry.number);
  leave_flush(shared, flush);
}

Result<FlushResult> build_flush(Shared& shared, std::shared_ptr<const SealedSet> sealed) {
  FlushResult out;
  out.sealed = std::move(sealed);
  for (const auto& [number, table] : out.sealed->tables) {
    const auto schema = std::ranges::find(out.sealed->schemas, number, [](const auto& s) { return s->collection; });
    // Rows that were deleted or replaced before the seal end here. Marks that come later do not
    // count: the committer copies them when it publishes.
    std::vector<uint32_t> rows;
    table->rows.visible_rows(out.sealed->seq, table->rows.row_count()).for_each([&](uint32_t row) { rows.push_back(row); });
    const size_t step = std::max<size_t>(shared.options.max_segment_rows, 1);
    for (size_t begin = 0; begin < rows.size(); begin += step) {
      const size_t end = std::min(begin + step, rows.size());
      FlushPart part;
      part.collection = number;
      part.table = table;
      part.rows.assign(rows.begin() + static_cast<std::ptrdiff_t>(begin), rows.begin() + static_cast<std::ptrdiff_t>(end));
      const uint64_t file = shared.take_file_number();
      shared.in_flush.add({segment_name(file)});  // before the file exists: a purge can look at any moment
      auto segment = write_new_segment(shared, **schema, file, {{&table->rows, part.rows}});
      if (!segment.ok()) {
        shared.in_flush.release({segment_name(file)});
        discard(shared, out);
        return segment.status();
      }
      part.segment = std::move(segment).value();
      out.parts.push_back(std::move(part));
    }
  }
  return out;
}

}  // namespace vw
