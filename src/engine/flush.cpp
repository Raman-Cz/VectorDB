#include "engine/flush.h"

#include <algorithm>

#include "base/plant.h"

namespace vw {

void delete_new_files(Shared& shared, const std::vector<uint64_t>& segments) {
  if (VW_PLANT("engine.failed_file_stays")) return;
  for (const uint64_t number : segments) {
    if (shared.health.read_only()) return;
    // An error leaves an orphan. The next open deletes it.
    static_cast<void>(shared.env.fs.remove(join_path(shared.folder, store::file_name(store::FileKind::kSegment, number))));
  }
}

Result<LiveSegment> write_new_segment(Shared& shared, const store::Schema& schema, const std::vector<Pick>& picks) {
  const auto stop = [&](const Status& status) {
    shared.health.stop_writing(status);
    return status;
  };
  auto content = build_content(schema, picks, shared.key, shared.pool);
  if (!content.ok()) return stop(content.status().with_context("build a segment"));
  LiveSegment out;
  out.entry.number = shared.take_file_number();
  out.entry.collection = schema.collection;
  out.entry.row_count = static_cast<uint32_t>(content->ids.size());
  if (shared.health.read_only()) return shared.health.error();
  const auto written = store::write_segment(shared.env.fs, shared.folder, shared.database_id, out.entry.number, shared.key, content.value());
  if (written.status().code() == Code::kResourceExhausted) {
    VW_PROBE("engine.flush_disk_full");
    delete_new_files(shared, {out.entry.number});
    return written.status();
  }
  if (!written.ok()) return stop(written.status());
  out.entry.bytes = written.value();
  auto file = Segment::open(shared.env.fs, shared.folder, shared.database_id, out.entry, schema, shared.key);
  if (!file.ok()) return stop(file.status().with_context("read a new segment again"));
  out.file = std::move(file).value();
  out.memory = std::make_shared<const Share>(Share{shared.budget, shared.budget->force(out.file->memory_bytes())});
  return out;
}

Result<FlushResult> build_flush(Shared& shared, std::shared_ptr<const SealedSet> sealed) {
  FlushResult out;
  out.sealed = std::move(sealed);
  std::vector<uint64_t> written;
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
      auto segment = write_new_segment(shared, **schema, {{&table->rows, part.rows}});
      if (!segment.ok()) {
        if (segment.status().code() == Code::kResourceExhausted) delete_new_files(shared, written);
        return segment.status();
      }
      part.segment = std::move(segment).value();
      written.push_back(part.segment.entry.number);
      out.parts.push_back(std::move(part));
    }
  }
  return out;
}

}  // namespace vw
