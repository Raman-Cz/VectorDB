// The steps have the numbers of DESIGN.md section 7. Steps 1 to 4 write nothing, except for a new
// folder. Step 6 is a normal flush of everything, and steps 7 and 8 are its publish.
#include "engine/recovery.h"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <utility>

#include "base/plant.h"
#include "engine/catalog.h"
#include "engine/flush.h"
#include "engine/no_throw.h"
#include "engine/state.h"

namespace vw {
namespace {

struct Files {
  bool has_manifest = false;
  std::vector<uint64_t> logs;
  std::vector<std::pair<std::string, uint64_t>> data;  // segments and graphs
  uint64_t highest = 0;
};

// Nobody reaches this by normal use: an epoch rises by at most 2^20 with each open. Above it, the
// next numbers could be too high for the manifest (its limit is 2^62), or start again at 0.
constexpr uint64_t kHighestNumber = uint64_t{1} << 61;

Status check_number(const std::string& file, const std::string& what, uint64_t number) {
  if (number <= kHighestNumber || VW_PLANT("engine.any_number_is_possible")) return {};
  return damaged(file + ": " + what + " " + std::to_string(number) + " is not possible. Nothing was changed");
}

Result<Files> list_files(Shared& shared) {
  VW_ASSIGN(const std::vector<std::string> names, shared.env.fs.list(shared.folder));
  Files out;
  const std::string manifest = store::file_name(store::FileKind::kManifest, 0);
  for (const std::string& name : names) {
    if (name == manifest) out.has_manifest = true;
    const uint64_t log = wal::log_number(name);
    const uint64_t data = store::parse_name(name).number;
    if (log != 0) out.logs.push_back(log);
    if (data != 0) out.data.emplace_back(name, data);
    VW_TRY(check_number(name, "the file number", std::max(log, data)));
    out.highest = std::max({out.highest, log, data});
  }
  return out;
}

class Opening {
 public:
  explicit Opening(Shared& shared) : shared_(shared), fs_(shared.env.fs), state_(shared) {}

  Result<Opened> run() {
    VW_TRY(fs_.create_folder(shared_.folder));
    const std::string note = "process " + std::to_string(::getpid()) + (shared_.options.lock_note.empty() ? "" : ", ") + shared_.options.lock_note;
    VW_ASSIGN(opened_.lock, fs_.lock(shared_.folder, note));                                     // step 1
    shared_.files.watch(opened_.lock.get());
    VW_ASSIGN(files_, list_files(shared_));
    VW_ASSIGN(manifest_, files_.has_manifest ? store::read_manifest(fs_, shared_.folder) : start_new_database());  // step 2
    VW_TRY(read_segments());                                                                      // step 3
    VW_TRY(read_log());                                                                           // step 4
    VW_TRY(write_manifest_again());                                                               // step 5
    VW_TRY(delete_orphans());
    VW_TRY(write_state());                                                                        // steps 6 to 8
    return std::move(opened_);
  }

  Status only_read(const std::function<void(const State&)>& look) {
    VW_ASSIGN(files_, list_files(shared_));
    if (!files_.has_manifest) return check_no_data_files();
    VW_ASSIGN(manifest_, store::read_manifest(fs_, shared_.folder));
    VW_TRY(read_segments());
    if (!VW_PLANT("engine.segments_not_looked_at_alone")) look(state_);
    VW_TRY(read_log());
    look(state_);
    return {};
  }

 private:
  Status read_segments() {
    shared_.database_id = manifest_.database_id;
    shared_.env.random.fill(shared_.key);
    return open_segments();
  }

  // A folder with data files is never a new database, whatever has happened to its manifest.
  Status check_no_data_files() const {
    if ((files_.data.empty() && files_.logs.empty()) || VW_PLANT("engine.missing_manifest_is_new")) return {};
    return damaged("the folder " + shared_.folder + " has data files, but no MANIFEST. Nothing was changed");
  }

  Result<store::Manifest> start_new_database() {
    VW_TRY(check_no_data_files());
    // The name of the folder itself is not safe yet, whoever created it.
    if (!VW_PLANT("engine.parent_folder_not_synced")) VW_TRY(make_folder_name_safe());
    store::Manifest empty;
    shared_.env.random.fill(empty.database_id);
    shared_.env.random.fill(empty.secret);
    empty.generation = 1;
    // Without this file, a crash after the first log would look like a lost manifest.
    if (!VW_PLANT("engine.no_empty_manifest_first")) VW_TRY(store::publish_manifest(fs_, shared_.folder, empty));
    return empty;
  }

  // After a failed sync, a second one would report success, although the name is not safe. So the
  // folder goes away, and the next open creates it again. The lock is held until the end. An open
  // that did not finish can have left a MANIFEST.tmp.
  Status make_folder_name_safe() {
    const Status synced = fs_.sync_folder(parent_folder(shared_.folder));
    if (synced.ok() || VW_PLANT("engine.unsafe_folder_stays")) return synced;
    if (!VW_PLANT("engine.unsafe_folder_keeps_a_file")) static_cast<void>(fs_.remove(join_path(shared_.folder, "MANIFEST.tmp")));
    static_cast<void>(fs_.remove(join_path(shared_.folder, "LOCK")));
    static_cast<void>(fs_.remove_folder(shared_.folder));  // fails if somebody has other files there
    return synced;
  }

  Status open_segments() {
    state_.start(manifest_);
    for (const store::Schema& schema : manifest_.schemas) VW_TRY(check_kinds(schema));
    for (const store::SegmentEntry& entry : manifest_.segments) {
      const auto schema = std::ranges::find(manifest_.schemas, entry.collection, &store::Schema::collection);
      auto file = Segment::open(fs_, shared_.folder, shared_.database_id, entry, *schema, shared_.key);
      if (file.status().code() == Code::kNotFound) {
        return damaged("segment " + std::to_string(entry.number) + " is in the manifest, but its file is missing");
      }
      if (!file.ok()) return file.status();
      LiveSegment segment;
      segment.entry = entry;
      segment.entry.marks.clear();
      segment.file = std::move(file).value();
      open_graphs(segment, *schema);
      segment.memory = std::make_shared<const Share>(Share{shared_.budget, shared_.budget->force(segment.file->memory_bytes())});
      state_.add_segment(entry.collection, std::move(segment));
    }
    state_.count_totals();
    return {};
  }

  // A graph can be built again, so a damaged one is only reported. Its file goes away after the next
  // publish.
  void open_graphs(LiveSegment& segment, const store::Schema& schema) {
    const std::map<uint32_t, uint64_t> graphs = segment.entry.graphs;
    for (const auto& [field, number] : graphs) {
      if (find_vector(schema, field) == nullptr) {  // the field was dropped, and so nobody needs it
        segment.entry.graphs.erase(field);
        old_graphs_.push_back(store::file_name(store::FileKind::kGraph, number));
        continue;
      }
      auto with_graph = segment.file->with_graph(fs_, shared_.folder, field, number);
      if (with_graph.ok()) {
        segment.file = std::move(with_graph).value();
        continue;
      }
      ++opened_.report.damaged_graphs;
      segment.entry.graphs.erase(field);
      old_graphs_.push_back(store::file_name(store::FileKind::kGraph, number));
    }
  }

  Status read_log() {
    next_group_ = manifest_.first_group;
    epoch_ = manifest_.epoch;
    for (const uint64_t number : {manifest_.epoch, manifest_.next_file_number, manifest_.generation, manifest_.next_collection,
                                  manifest_.flushed_seq, manifest_.durable_group}) {
      VW_TRY(check_number("MANIFEST", "the number", number));
    }
    if (manifest_.oldest_log == 0) return check_no_requests();
    const auto apply = [&](const wal::GroupHeader& header, ByteSpan payload) { return apply_group(header, payload); };
    const auto report = wal::read_logs(fs_, shared_.folder, {manifest_.database_id, manifest_.secret}, manifest_.oldest_log,
                                       manifest_.first_group, manifest_.durable_group, apply);
    if (!report.ok() && VW_PLANT("engine.log_error_is_the_end")) return {};
    if (!report.ok()) return report.status().with_context("read the log");
    next_group_ = report->next_group;
    VW_TRY(check_number(report->last_epoch_file, "the epoch", report->last_epoch));
    epoch_ = std::max(epoch_, report->last_epoch);
    files_.highest = std::max(files_.highest, report->last_number);
    opened_.report.dropped_file = report->dropped_file;
    opened_.report.dropped_at = report->dropped_at;
    opened_.report.dropped_bytes = report->dropped_bytes;
    opened_.report.clean_end = ended_with_a_close(manifest_, report.value());
    return {};
  }

  // The first log is named by a manifest before a group goes into it. So a log with a group and a
  // manifest without a log do not belong together.
  Status check_no_requests() {
    for (const uint64_t number : files_.logs) {
      VW_ASSIGN(const auto file, fs_.open_read(join_path(shared_.folder, wal::log_name(number))));
      VW_ASSIGN(const uint64_t size, file->size());
      if (size > kBlockSize) return damaged(wal::log_name(number) + " holds requests, but the manifest says that there is no log yet");
    }
    opened_.report.clean_end = true;  // without a log, no request was ever accepted
    return {};
  }

  Status apply_group(const wal::GroupHeader& header, ByteSpan payload) {
    if (header.first_seq != state_.seq() + 1) {
      return damaged("group " + std::to_string(header.group) + " starts with request " + std::to_string(header.first_seq) +
                     ", expected " + std::to_string(state_.seq() + 1));
    }
    if (VW_PLANT("engine.replay_deletes_first")) {
      VW_ASSIGN(std::vector<Request> requests, read_requests(payload, header.count));
      std::ranges::stable_partition(requests, [](const Request& r) { return std::holds_alternative<DeleteRows>(r); });
      for (Request& request : requests) VW_TRY(apply_request(std::move(request), header.time_ms));
      return {};
    }
    return for_each_request(payload, header.count, [&](Request request) { return apply_request(std::move(request), header.time_ms); });
  }

  // A fault can come after some requests of the group. Then the open fails, and all this memory goes away.
  Status apply_request(Request request, uint64_t time_ms) {
    auto change = state_.check_logged(std::move(request));
    if (!change.ok()) return change.status().with_context("request " + std::to_string(state_.seq() + 1));
    Reservation memory;
    if (const auto* put = std::get_if<PutRows>(&change->request)) {
      // The rows were accepted once, so they are never refused now. The budget may be passed.
      uint64_t bytes = 0;
      for (size_t i = 0; i < put->rows.size(); ++i) bytes += stored_bytes(put->rows[i]);
      memory = shared_.budget->force(bytes);
    }
    state_.apply(std::move(change).value(), time_ms, std::move(memory));
    ++opened_.report.replayed_requests;
    return {};
  }

  // A backup has the secret and the file numbers of its original. With steps of 1, both would reach
  // the same epochs, and old groups of the original could look valid in a new log of the backup.
  uint64_t epoch_step() {
    std::array<uint8_t, 4> random{};
    shared_.env.random.fill(random);
    const uint32_t number = ByteReader(random).get<uint32_t>();
    return VW_PLANT("engine.epoch_rises_by_one") ? 1 : 1 + number % 1'048'576;
  }

  // The manifest that was read may exist only in the cache of the OS. Before anything is deleted,
  // it must be safe. It stays what it was: its marks and schemas belong to its flushed_seq.
  Status write_manifest_again() {
    shared_.next_file = std::max(manifest_.next_file_number, VW_PLANT("engine.file_number_from_manifest") ? 1 : files_.highest + 1);
    manifest_.epoch = epoch_ + (VW_PLANT("engine.epoch_not_raised") ? 0 : epoch_step());
    if (VW_PLANT("engine.new_marks_in_old_manifest")) manifest_.segments = state_.entries(manifest_.flushed_seq);
    ++manifest_.generation;
    manifest_.next_file_number = shared_.next_file.load();
    if (VW_PLANT("engine.no_empty_manifest_first")) return {};  // planted together, see DESIGN.md section 16
    return store::publish_manifest(fs_, shared_.folder, manifest_);
  }

  Status delete_orphans() {
    std::set<uint64_t> listed;
    for (const store::SegmentEntry& entry : manifest_.segments) {
      listed.insert(entry.number);
      for (const auto& [field, number] : entry.graphs) listed.insert(number);
    }
    for (const auto& [name, number] : files_.data) {
      if (listed.contains(number)) continue;
      const Status removed = fs_.remove(join_path(shared_.folder, name));
      if (removed.ok()) {
        ++opened_.report.removed_orphans;
      } else {
        shared_.unused.add(name);  // the committer tries it again
      }
    }
    return {};
  }

  Status write_state() {
    const uint64_t number = shared_.take_file_number();
    const auto sealed = state_.seal(number, next_group_);
    auto flush = build_flush(shared_, sealed);                                                    // step 6
    if (!flush.ok()) return give_up(flush.status());
    auto log = wal::LogWriter::create(fs_, shared_.folder, {manifest_.database_id, manifest_.secret}, number,
                                      manifest_.epoch, next_group_);                              // step 7
    if (!log.ok()) {
      if (log.status().code() != Code::kResourceExhausted) shared_.health.stop_writing(log.status());
      discard(shared_, flush.value());
      return give_up(log.status());
    }
    opened_.committer = std::make_unique<Committer>(shared_, std::move(state_), manifest_, std::move(log).value(),
                                                    files_.logs);
    opened_.committer->add_sealed(sealed);
    const Status published = opened_.committer->publish_flush(flush.value());                     // steps 7 and 8
    if (published.code() == Code::kResourceExhausted) discard(shared_, flush.value());
    if (!published.ok()) return give_up(published);
    if (old_graphs_.empty()) return {};
    for (std::string& name : old_graphs_) shared_.unused.add(std::move(name));
    return delete_unused(shared_);
  }

  // The files that this open has written so far take space for nothing. After a failed write or
  // sync, delete_unused() does nothing.
  Status give_up(const Status& error) {
    static_cast<void>(delete_unused(shared_));
    return error;
  }

  Shared& shared_;
  Fs& fs_;
  State state_;
  Opened opened_;
  Files files_;
  store::Manifest manifest_;
  std::vector<std::string> old_graphs_;  // the old manifest names them
  uint64_t next_group_ = 1;
  uint64_t epoch_ = 0;
};

}  // namespace

Result<Opened> open_folder(Shared& shared) {
  auto opened = Opening(shared).run();
  if (!opened.ok()) shared.files.watch(nullptr);  // the lock is gone
  // The next open starts from the disk again. So a change without memory is only a failed try here.
  if (opened.status().code() == Code::kOutcomeUnknown) return no_memory();
  return opened;
}

bool ended_with_a_close(const store::Manifest& manifest, const wal::LogReport& report) {
  return report.clean_end && report.next_group == manifest.durable_group + 1;
}

Status try_open(Shared& shared, const std::function<void(const State&)>& look) { return Opening(shared).only_read(look); }

}  // namespace vw
