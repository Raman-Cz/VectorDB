// The check of a folder that nobody has open. An open would write: it repeats the log, starts a new
// one and deletes old files. So this check runs only the reading steps of an open (try_open), and
// then reads every file completely. It sees the disk through ReadOnlyFs, so it cannot write.
#include <algorithm>
#include <utility>

#include "base/checksum.h"
#include "base/plant.h"
#include "engine/check.h"
#include "engine/database.h"
#include "engine/double_ids.h"
#include "engine/no_throw.h"
#include "engine/read_only_fs.h"
#include "engine/recovery.h"
#include "engine/request.h"
#include "engine/salvage_report.h"
#include "engine/salvage_segment.h"
#include "engine/salvage_source.h"
#include "engine/target_folder.h"
#include "fs/look_lock.h"
#include "store/segment_remains.h"

namespace vw {
namespace {

class FolderChecker {
 public:
  explicit FolderChecker(Shared& shared) : shared_(shared), fs_(shared.env.fs) {}

  Result<CheckReport> run() {
    VW_ASSIGN(names_, fs_.list(shared_.folder));
    CheckReport out;
    const Status opened = try_open(shared_, [&](const State& state) { check_ids_of(state); });
    if (!opened.ok()) out.open_error = opened.to_string();
    const auto manifest = store::read_manifest(fs_, shared_.folder);
    if (manifest.ok()) {
      shared_.database_id = manifest->database_id;
      check_segments(manifest.value());
      check_logs(manifest.value(), opened.ok());
    } else if (opened.ok()) {
      notes_.push_back("The folder holds no database yet. An open creates a new one");
    } else {
      const bool missing = manifest.status().code() == Code::kNotFound;
      problems_.add("MANIFEST", (missing ? "the file is missing" : reason_of(manifest.status(), "MANIFEST")) +
                                    ". Without it, nobody knows which files count, so no other file was checked");
    }
    if (opened.ok()) note_old_files(manifest.ok() ? manifest.value() : store::Manifest());
    if (manifest.ok()) note_ids_not_checked(opened.ok());
    out.problems = problems_.take();
    // The open can also refuse files that are good one by one, but do not belong together.
    if (out.problems.empty() && !opened.ok()) out.problems.push_back(opened.message());
    out.notes = std::move(notes_);
    return out;
  }

 private:
  // Runs for the segments alone, and again after the requests of the logs. The first run is needed
  // because a delete in the log can hide one of two visible rows. The other one would stay for ever.
  void check_ids_of(const State& state) {
    if (double_ids_ || !ids_left_out_.empty()) return;  // the second run would say the same again
    const auto hash = [&](std::string_view id) { return siphash(as_bytes(id), shared_.key); };
    for (const auto& [number, collection] : state.collections()) {
      if (collection.dropped_at != 0) continue;
      const VisibleRows rows{collection.schema->name, State::sources(collection), state.seq()};
      const auto lines = find_double_ids(rows, hash, *shared_.budget, 0);
      if (!lines.ok()) {
        ids_left_out_ = lines.status().message();
        return;
      }
      for (const std::string& line : lines.value()) problems_.add("MANIFEST", line);  // it holds the marks
      double_ids_ = double_ids_ || !lines->empty();
    }
  }

  void note_ids_not_checked(bool opens) {
    const std::string reason = opens ? ids_left_out_ : "an open refuses the folder";
    if (reason.empty() || double_ids_ || VW_PLANT("engine.left_out_search_not_noted")) return;
    notes_.push_back("The search for ids that are visible more than once is not complete: " + reason);
  }

  void check_segments(const store::Manifest& manifest) {
    for (const store::SegmentEntry& entry : manifest.segments) {
      const store::Schema& schema = *std::ranges::find(manifest.schemas, entry.collection, &store::Schema::collection);
      check_segment(entry, schema);
      if (!problems_.empty() && VW_PLANT("engine.folder_check_stops_early")) return;
    }
  }

  void check_segment(const store::SegmentEntry& entry, const store::Schema& schema) {
    const std::string name = store::file_name(store::FileKind::kSegment, entry.number);
    auto opened = Segment::open(fs_, shared_.folder, shared_.database_id, entry, schema, shared_.key);
    std::shared_ptr<Segment> segment = opened.ok() ? std::move(opened).value() : nullptr;
    const Reservation memory = shared_.budget->force(segment == nullptr ? 0 : segment->memory_bytes());
    const Status status = segment == nullptr ? opened.status() : segment->check_all(schema);
    if (!status.ok() && !list_bad_parts(entry.number, name)) add_fault(name, status, "");
    for (const auto& [field, number] : entry.graphs) check_graph(segment, schema, field, number);
  }

  // One line for each damaged part. False if there is none: then every checksum is right, and the
  // content is wrong.
  bool list_bad_parts(uint64_t number, const std::string& name) {
    const auto remains = store::SegmentRemains::open(fs_, shared_.folder, shared_.database_id, number);
    if (!remains.ok()) return false;
    const auto parts = remains.value()->find_bad_parts();
    for (const std::string& fault : remains.value()->faults()) problems_.add(name, fault);
    for (const auto& part : parts) problems_.add(name, name_of(part));
    return !parts.empty() || !remains.value()->faults().empty();
  }

  void check_graph(std::shared_ptr<Segment>& segment, const store::Schema& schema, uint32_t field, uint64_t number) {
    const std::string name = store::file_name(store::FileKind::kGraph, number);
    const bool usable = segment != nullptr && segment->with_graph(fs_, shared_.folder, field, number).ok();
    const Status status = check_graph_file(shared_, segment, schema, field, number);
    // An open reads the whole file, but it does not compare the graph with the vectors.
    if (!status.ok()) add_fault(name, status, usable ? "" : ". No row is lost by that: an open ignores this graph and builds a new one");
  }

  void add_fault(const std::string& name, const Status& status, const std::string& remark) {
    problems_.add(name, (status.code() == Code::kNotFound ? "the file is missing" : reason_of(status, name)) + remark);
  }

  void check_logs(const store::Manifest& manifest, bool opens) {
    if (manifest.oldest_log == 0) return;
    const wal::Identity identity{manifest.database_id, manifest.secret};
    uint64_t seq = manifest.flushed_seq;
    const auto count = [&](const wal::GroupHeader& header, ByteSpan payload) -> Status {
      seq += header.count;
      return read_requests(payload, header.count).status().with_context("group " + std::to_string(header.group));
    };
    const auto read = wal::read_logs(fs_, shared_.folder, identity, manifest.oldest_log, manifest.first_group, manifest.durable_group, count);
    if (!read.ok()) {
      problems_.add("the logs", read.status().message());
      return list_bad_groups(manifest, identity);
    }
    if (seq > manifest.flushed_seq && opens) {
      notes_.push_back("The logs hold " + count_of(seq - manifest.flushed_seq, "request") + " that no segment holds yet. An open writes them into segments");
    }
    if (!read->dropped_file.empty() && !VW_PLANT("engine.torn_end_not_noted")) {
      notes_.push_back(read->dropped_file + ": the end is torn from byte " + std::to_string(read->dropped_at) + " on, as a crash leaves it. An open drops " +
                       count_of(read->dropped_bytes, "byte") + ". Nothing shows that a write in them was confirmed");
    }
    if (!ended_with_a_close(manifest, read.value()) && !VW_PLANT("engine.open_end_not_noted")) note_open_end(seq);
  }

  void list_bad_groups(const store::Manifest& manifest, const wal::Identity& identity) {
    std::vector<LogSource> logs;
    for (const std::string& name : names_) {
      const uint64_t number = wal::log_number(name);
      if (number >= manifest.oldest_log && number != 0) logs.push_back({number, identity});
    }
    Problems found;
    static_cast<void>(find_groups(fs_, shared_.folder, std::move(logs), &manifest, found));
    problems_.append(std::move(found));
  }

  // No fault, but the user must know it: confirmed requests can be missing.
  void note_open_end(uint64_t seq) {
    uint64_t newest = 0;
    for (const std::string& name : names_) newest = std::max(newest, wal::log_number(name));
    notes_.push_back(wal::log_name(newest) + ": " + no_clean_end(seq));
  }

  // Files that a crash or a refused delete has left.
  void note_old_files(const store::Manifest& manifest) {
    std::vector<std::string> live;
    for (const store::SegmentEntry& entry : manifest.segments) {
      live.push_back(store::file_name(store::FileKind::kSegment, entry.number));
      for (const auto& [field, number] : entry.graphs) live.push_back(store::file_name(store::FileKind::kGraph, number));
    }
    std::ranges::sort(live);
    for (const std::string& name : names_) {
      const uint64_t log = wal::log_number(name);
      const bool old_log = log != 0 && (manifest.oldest_log == 0 || log < manifest.oldest_log);
      const bool orphan = store::parse_name(name).number != 0 && !std::ranges::binary_search(live, name);
      if ((!old_log && !orphan && name != "MANIFEST.tmp") || VW_PLANT("engine.orphans_not_noted")) continue;
      notes_.push_back(name + " does not belong to the database. An open deletes it");
    }
  }

  Shared& shared_;
  Fs& fs_;
  std::vector<std::string> names_;
  Problems problems_;
  std::vector<std::string> notes_;
  bool double_ids_ = false;
  std::string ids_left_out_;  // the reason
};

Result<CheckReport> check_closed_folder(Env& env, const std::string& folder, uint64_t memory_budget) {
  VW_ASSIGN(const std::string path, env.fs.full_path(without_last_slashes(folder)));
  const auto lock = look_lock(env.fs, path);  // without a LOCK file, nobody has it open
  if (lock.status().code() == Code::kLocked && !VW_PLANT("engine.check_of_open_folder")) {
    return Status(Code::kLocked, lock.status().message() + ". A server that runs checks its own files: POST /v1/admin/check");
  }
  if (!lock.ok() && lock.status().code() != Code::kNotFound && lock.status().code() != Code::kLocked) return lock.status();
  ReadOnlyFs disk(env.fs);
  Env view{disk, env.clock, env.random};
  Options options;
  options.manual = true;  // no threads
  options.memory_budget = memory_budget;
  Shared shared(view, path, options);
  return FolderChecker(shared).run();
}

}  // namespace

Result<CheckReport> check_folder(Env& env, const std::string& folder, uint64_t memory_budget) {
  return no_throw([&] { return check_closed_folder(env, folder, memory_budget); });
}

}  // namespace vw
