// Reads what is left of a damaged database, in the order of time, and writes it to a new one.
#include <algorithm>
#include <map>
#include <utility>

#include "base/plant.h"
#include "engine/catalog.h"
#include "engine/database.h"
#include "engine/no_throw.h"
#include "engine/salvage_fs.h"
#include "engine/salvage_segment.h"
#include "engine/salvage_source.h"
#include "engine/salvage_writer.h"
#include "engine/target_folder.h"
#include "fs/look_lock.h"

namespace vw {
namespace {

// Goes over the segments and the requests, the oldest first.
class Replay {
 public:
  Replay(Fs& fs, const std::string& folder, SalvageSource source, SalvageWriter& writer, Problems& problems)
      : fs_(fs), folder_(folder), source_(std::move(source)), writer_(writer), problems_(problems) {}

  const std::map<uint64_t, store::Schema>& collections() const { return source_.collections; }

  Status run() {
    for (const GroupSource& group : source_.groups) {
      uint64_t seq = group.group.header.first_seq;
      for (const Request& request : read_group_requests(fs_, folder_, source_.logs.at(group.log), group, problems_)) {
        VW_TRY(write_segments_before(seq));
        // A group can start with requests that the segments hold already.
        if (seq > source_.flushed_seq) VW_TRY(apply(request, wal::log_name(group.log)));
        ++seq;
      }
    }
    VW_TRY(write_segments_before(~uint64_t{0}));
    for (const auto& [file, count] : rows_without_schema_) {
      problems_.add(file, "the schema of a collection is lost, so nobody knows its name and its fields. Lost: " + count_of(count, "row"));
    }
    for (const auto& [file, count] : values_without_field_) {
      problems_.add(file, "the change that added a field is lost, so nobody knows its name. Lost: " + count_of(count, "value"));
    }
    return {};
  }

 private:
  // Null if the rows of this collection are left out: it was dropped, or its schema is lost.
  const store::Schema* schema_of(uint64_t collection) const {
    const auto found = source_.collections.find(collection);
    return found == source_.collections.end() ? nullptr : &found->second;
  }

  Status write_segments_before(uint64_t seq) {
    const uint64_t late = VW_PLANT("engine.segment_one_request_late") ? 1 : 0;
    for (; next_segment_ < source_.segments.size() && source_.segments[next_segment_].newest_seq + late < seq; ++next_segment_) {
      const SegmentSource& segment = source_.segments[next_segment_];
      const store::Schema* schema = schema_of(segment.collection);
      if (const auto dropped = source_.dropped.find(segment.collection); dropped != source_.dropped.end()) {
        report_unused_segment(fs_, folder_, source_.database_id, segment, dropped->second, problems_);
      }
      if (schema == nullptr) continue;  // dropped, or find_source() has reported it
      const std::string file = store::file_name(store::FileKind::kSegment, segment.number);
      VW_TRY(salvage_segment(fs_, folder_, source_.database_id, segment, *schema, problems_,
                             [&](Row row) { return writer_.put(segment.collection, file, std::move(row)); }));
    }
    return {};
  }

  // The schemas were read before, and every row gets the last one.
  Status apply(const Request& request, const std::string& file) {
    if (const auto* put = std::get_if<PutRows>(&request)) {
      const store::Schema* schema = schema_of(put->collection);
      if (schema == nullptr && !source_.dropped.contains(put->collection)) rows_without_schema_[file] += put->rows.size();
      if (schema == nullptr) return {};
      for (const StoredRow& row : put->rows) VW_TRY(writer_.put(put->collection, file, make_row(*schema, row, file)));
    }
    if (const auto* removed = std::get_if<DeleteRows>(&request)) {
      if (schema_of(removed->collection) == nullptr) return {};
      for (const std::string& id : removed->ids) VW_TRY(writer_.remove(removed->collection, id));
    }
    return {};
  }

  Row make_row(const store::Schema& schema, const StoredRow& stored, const std::string& file) {
    Row row;
    row.id = stored.id;
    // A field that was dropped later is left out on purpose. One with a higher number is unknown.
    const auto miss = [&](uint32_t field) {
      if (field >= schema.next_field_id) ++values_without_field_[file];
    };
    for (const StoredVector& vector : stored.vectors) {
      const store::VectorField* field = find_vector(schema, vector.field);
      if (field != nullptr) row.vectors.emplace(field->name, vector.values);
      else miss(vector.field);
    }
    for (const StoredText& text : stored.texts) {
      const store::TextField* field = find_text(schema, text.field);
      if (field != nullptr) row.texts.emplace(field->name, text.text);
      else miss(text.field);
    }
    auto metadata = filter::read_object(stored.metadata);
    if (metadata.ok()) row.metadata = std::move(metadata).value();
    else problems_.add(file, "a value is not usable: " + metadata.status().message() + ". Lost: the metadata of 1 row");
    return row;
  }

  Fs& fs_;
  const std::string& folder_;
  const SalvageSource source_;
  SalvageWriter& writer_;
  Problems& problems_;
  size_t next_segment_ = 0;
  std::map<std::string, uint64_t> rows_without_schema_;  // by file
  std::map<std::string, uint64_t> values_without_field_;
};

Result<uint64_t> write_new_database(Env& env, const std::string& source, TargetFolder& target, uint64_t memory_budget,
                                    SalvageWriter& writer, Problems& problems) {
  SalvageFs fs(env.fs);
  VW_ASSIGN(SalvageSource found, find_source(fs, source, problems));
  Replay replay(fs, source, std::move(found), writer, problems);
  target.release_lock();
  VW_TRY(writer.open(env, target.path(), memory_budget, replay.collections()));
  VW_TRY(replay.run());
  return writer.finish();
}

}  // namespace

namespace {

Result<SalvageReport> salvage_folder(Env& env, const std::string& source, const std::string& target, uint64_t memory_budget) {
  VW_ASSIGN(const std::string folder, env.fs.full_path(without_last_slashes(source)));
  auto lock = look_lock(env.fs, folder);  // without a LOCK file, nobody has it open
  if (!lock.ok() && lock.status().code() != Code::kNotFound && !VW_PLANT("engine.salvage_of_open_source")) return lock.status();
  if (lock.ok() && VW_PLANT("engine.source_not_kept_locked")) lock.value().reset();
  VW_ASSIGN(TargetFolder claimed, TargetFolder::claim(env.fs, folder, target));
  Problems problems;
  SalvageWriter writer(problems);
  const auto rows = no_throw([&] { return write_new_database(env, folder, claimed, memory_budget, writer, problems); });
  if (rows.ok()) return SalvageReport{rows.value(), problems.take(), problems.take_notes()};
  writer.close();
  return claimed.give_up(rows.status().with_context("nothing was salvaged"));
}

}  // namespace

Result<SalvageReport> salvage(Env& env, const std::string& source, const std::string& target, uint64_t memory_budget) {
  return no_throw([&] { return salvage_folder(env, source, target, memory_budget); });
}

}  // namespace vw
