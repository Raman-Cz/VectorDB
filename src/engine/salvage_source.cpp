#include "engine/salvage_source.h"

#include <algorithm>
#include <utility>

#include "base/plant.h"
#include "engine/rows.h"
#include "engine/segment_sections.h"
#include "store/segment_remains.h"

namespace vw {
namespace {

class Finder {
 public:
  Finder(Fs& fs, const std::string& folder, Problems& problems) : fs_(fs), folder_(folder), problems_(problems) {}

  Result<SalvageSource> run() {
    VW_TRY(list_files());
    VW_TRY(find_manifest());
    for (const LogSource& log : logs_) {
      if (log.identity.has_value()) out_.logs.emplace(log.number, *log.identity);
    }
    out_.groups = find_groups(fs_, folder_, logs_, manifest_.has_value() ? &*manifest_ : nullptr, problems_);
    read_schemas_of_logs();
    if (manifest_.has_value()) take_segments_of_manifest();
    else take_all_segments();
    drop_older_names();
    return std::move(out_);
  }

 private:
  Status list_files() {
    VW_ASSIGN(const std::vector<std::string> names, fs_.list(folder_));
    for (const std::string& name : names) {
      if (const uint64_t number = wal::log_number(name); number != 0) logs_.push_back({number, std::nullopt});
      const store::ParsedName parsed = store::parse_name(name);
      if (parsed.number != 0 && parsed.kind == store::FileKind::kSegment) segments_.push_back(parsed.number);
      has_manifest_file_ = has_manifest_file_ || name == kManifestName;
    }
    std::ranges::sort(segments_);
    if (has_manifest_file_ || !logs_.empty() || !segments_.empty()) return {};
    return {Code::kNotFound, "the folder " + folder_ + " has no file of a database"};
  }

  Status find_manifest() {
    auto manifest = store::read_manifest(fs_, folder_);
    if (manifest.ok()) {
      manifest_ = std::move(manifest).value();
      out_.database_id = manifest_->database_id;
      out_.flushed_seq = manifest_->flushed_seq;
      for (LogSource& log : logs_) log.identity = wal::Identity{manifest_->database_id, manifest_->secret};
      return {};
    }
    const std::string what = has_manifest_file_ ? "it cannot be used: " + reason_of(manifest.status(), kManifestName) : "it is missing";
    problems_.add(kManifestName, what + ". The list of the deleted rows is lost with it, so deleted rows can be back");
    problems_.newer_data_can_be_missing();  // a file can be missing, and nobody knows
    find_identities();
    return {};
  }

  // Nearly always, all files say the same. A file of another database is left out by its reader.
  void find_identities() {
    std::map<store::Id16, uint64_t> ids;
    std::map<store::Id16, uint64_t> secrets;
    for (const uint64_t number : segments_) {
      const auto file = fs_.open_read(join_path(folder_, store::file_name(store::FileKind::kSegment, number)));
      const auto id = file.ok() ? store::database_id_of_file(*file.value()) : std::nullopt;
      if (id.has_value()) ++ids[*id];
    }
    for (LogSource& log : logs_) {
      const auto file = fs_.open_read(join_path(folder_, wal::log_name(log.number)));
      if (file.ok()) log.identity = wal::identity_of_log(*file.value());
      if (log.identity.has_value()) ++ids[log.identity->database_id];
    }
    out_.database_id = most_common(ids);
    for (const LogSource& log : logs_) {
      if (log.identity.has_value() && log.identity->database_id == out_.database_id) ++secrets[log.identity->secret];
    }
    for (LogSource& log : logs_) {
      if (log.identity.has_value()) log.identity->database_id = out_.database_id;  // the reader compares it with the header
      else if (!secrets.empty() && !VW_PLANT("engine.salvage_needs_own_secret")) log.identity = wal::Identity{out_.database_id, most_common(secrets)};
    }
  }

  static store::Id16 most_common(const std::map<store::Id16, uint64_t>& counts) {
    const auto best = std::ranges::max_element(counts, {}, [](const auto& entry) { return entry.second; });
    return best == counts.end() ? store::Id16{} : best->first;
  }

  void take_segments_of_manifest() {
    for (store::Schema& schema : manifest_->schemas) offer(std::move(schema), kManifestName);
    for (store::SegmentEntry& entry : manifest_->segments) {
      if (VW_PLANT("engine.salvage_ignores_marks")) entry.marks.clear();
      out_.segments.push_back({entry.number, entry.collection, 0, entry.row_count, std::move(entry.marks)});
    }
  }

  // Without a manifest, each segment says itself what it holds.
  void take_all_segments() {
    for (const uint64_t number : segments_) {
      const std::string name = store::file_name(store::FileKind::kSegment, number);
      const auto remains = store::SegmentRemains::open(fs_, folder_, out_.database_id, number);
      if (!remains.ok()) {
        problems_.add(name, "the file cannot be used: " + reason_of(remains.status(), name) + ". Lost: all rows in it");
        continue;
      }
      const auto bytes = remains.value()->extra(sections::kOrigin);
      auto origin = bytes.ok() ? sections::Origin::read(bytes.value()) : Result<sections::Origin>(bytes.status());
      if (!origin.ok()) {
        problems_.add(name, "the part that names the collection and its fields cannot be read. Lost: " +
                                count_of(remains.value()->row_count(), "row"));
        continue;
      }
      out_.segments.push_back({number, origin->schema.collection, origin->newest_seq, std::nullopt, {}});
      offer(std::move(origin->schema), name);
    }
    if (VW_PLANT("engine.salvage_order_by_number")) return;
    std::ranges::stable_sort(out_.segments, {}, &SegmentSource::newest_seq);
  }

  void read_schemas_of_logs() {
    std::erase_if(out_.groups, [&](const GroupSource& group) {
      std::vector<Request> requests = read_group_requests(fs_, folder_, out_.logs.at(group.log), group, problems_);
      for (Request& request : requests) {
        if (auto* set = std::get_if<SetSchema>(&request)) offer(std::move(set->schema), wal::log_name(group.log));
        if (const auto* drop = std::get_if<DropCollection>(&request)) out_.dropped.emplace(drop->collection, "");
      }
      return requests.empty();  // it cannot be used, and that is reported now
    });
  }

  // Keeps the newest schema of each collection.
  void offer(store::Schema schema, const std::string& file) {
    if (const Status kinds = check_kinds(schema); !kinds.ok()) {
      problems_.add(file, "a schema of the collection " + schema.name + " cannot be used: " + kinds.message());
      return;
    }
    store::Schema& known = out_.collections[schema.collection];
    if (known.collection == 0 || schema.version > known.version) known = std::move(schema);
  }

  // A name belongs to one collection at a time. So if two have the same name, the older one was
  // dropped, also if the log of the drop is lost.
  void drop_older_names() {
    std::map<std::string, uint64_t> newest;
    for (const auto& [number, schema] : out_.collections) {
      if (out_.dropped.contains(number)) continue;
      const auto [entry, is_new] = newest.emplace(schema.name, number);
      if (!is_new && !VW_PLANT("engine.older_name_not_dropped")) out_.dropped.emplace(std::exchange(entry->second, number), "");
    }
    for (auto& [number, name] : out_.dropped) {
      const auto schema = out_.collections.find(number);
      if (schema == out_.collections.end()) continue;
      name = schema->second.name;
      out_.collections.erase(schema);
    }
  }

  Fs& fs_;
  const std::string& folder_;
  Problems& problems_;
  const std::string kManifestName = store::file_name(store::FileKind::kManifest, 0);
  bool has_manifest_file_ = false;
  std::vector<LogSource> logs_;
  std::vector<uint64_t> segments_;
  std::optional<store::Manifest> manifest_;
  SalvageSource out_;
};

}  // namespace

Result<SalvageSource> find_source(Fs& fs, const std::string& folder, Problems& problems) {
  return Finder(fs, folder, problems).run();
}

}  // namespace vw
