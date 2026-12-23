#include "engine/check.h"

#include <algorithm>
#include <utility>

#include "base/checksum.h"
#include "base/plant.h"
#include "engine/double_ids.h"
#include "engine/read_only_fs.h"
#include "engine/request.h"
#include "engine/segment.h"
#include "wal/layout.h"
#include "wal/wal.h"

namespace vw {
namespace {

// --- The logs, as they were when the hold began ---

class LogPartFile final : public ReadOnlyFile {
 public:
  LogPartFile(std::unique_ptr<File> file, uint64_t bytes) : ReadOnlyFile(std::move(file)), bytes_(bytes) {}
  Result<uint64_t> size() override { return bytes_; }
  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
    if (offset >= bytes_) return size_t{0};
    return ReadOnlyFile::read_at(offset, out.first(std::min<uint64_t>(out.size(), bytes_ - offset)));
  }

 private:
  const uint64_t bytes_;
};

// The newest log grows while the check runs. So the check sees only the logs on hold, each up to its
// safe length.
class HeldLogs final : public ReadOnlyFs {
 public:
  HeldLogs(Fs& disk, const FileHold& hold) : ReadOnlyFs(disk), hold_(hold) {}
  Result<std::vector<std::string>> list(const std::string&) override {
    std::vector<std::string> names;
    for (const LogPart& log : hold_.logs()) names.push_back(wal::log_name(log.number));
    std::ranges::sort(names);
    return names;
  }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    const auto log = std::ranges::find_if(hold_.logs(), [&](const LogPart& part) { return path.ends_with("/" + wal::log_name(part.number)); });
    if (log == hold_.logs().end()) return Status(Code::kNotFound, path + " is not on hold");
    VW_ASSIGN(auto file, disk_.open_read(path));
    return std::unique_ptr<File>(std::make_unique<LogPartFile>(std::move(file), log->bytes));
  }

 private:
  const FileHold& hold_;
};

// --- Graphs ---

constexpr uint32_t kGraphQueries = 20;
constexpr uint32_t kGraphEffort = 100;  // the quality of a graph was measured with it after the build

// Asks for the rows near some stored vectors, with the graph and without it. A graph is used only if
// it once found 95% of the best rows. So one that now finds less than half belongs to other vectors.
Status check_graph_answers(const Segment& segment, const store::VectorField& field) {
  const Bitmap with_vector = segment.with_vector(field.id, segment.row_count());
  std::vector<uint32_t> rows;
  with_vector.for_each([&](uint32_t row) { rows.push_back(row); });
  uint64_t best = 0;
  uint64_t found = 0;
  const auto queries = static_cast<uint32_t>(std::min<size_t>(kGraphQueries, rows.size()));
  for (uint32_t i = 0; i < queries; ++i) {
    VectorQuery query;
    query.field = field.id;
    query.vector = segment.vector(field.id, rows[uint64_t{i} * rows.size() / queries]);
    query.k = 10;
    query.effort = kGraphEffort;
    VW_ASSIGN(const VectorAnswer by_graph, segment.search_vector(query, with_vector));
    if (!by_graph.used_graph) return {};  // too few rows, or not trusted: no search uses this graph
    query.exact = true;
    VW_ASSIGN(const VectorAnswer exact, segment.search_vector(query, with_vector));
    if (exact.hits.empty()) return damaged("a stored vector does not find any row");
    best += exact.hits.size();
    found += static_cast<uint64_t>(std::ranges::count_if(by_graph.hits, [&](const VectorHit& hit) { return hit.score >= exact.hits.back().score; }));
  }
  if (2 * found >= best || (found > 0 && VW_PLANT("engine.one_right_row_is_enough")) || VW_PLANT("engine.graph_answers_not_checked")) return {};
  return damaged("the graph finds only " + std::to_string(found) + " of " + std::to_string(best) + " best rows, so it does not fit the vectors");
}

class Checker {
 public:
  Checker(Shared& shared, const FileHold& hold) : shared_(shared), hold_(hold), fs_(shared.env.fs) {}

  Status run() {
    VW_TRY(name_file("MANIFEST", check_manifest_file()));
    const store::Manifest& manifest = hold_.manifest();
    for (const store::SegmentEntry& entry : manifest.segments) {
      const auto schema = std::ranges::find(manifest.schemas, entry.collection, &store::Schema::collection);
      VW_TRY(check_segment(entry, *schema));
    }
    return check_logs();
  }

 private:
  // Each fault says which file it is in, also if the code that found it does not know the name.
  static Status name_file(const std::string& name, const Status& status) {
    if (status.ok()) return status;
    if (status.code() == Code::kNotFound) return damaged(name + " is missing");
    return status.message().find(name) != std::string::npos ? status : status.with_context(name);
  }

  // A publish can have replaced the file since the hold began. Then it is a later one.
  Status check_manifest_file() const {
    VW_ASSIGN(const store::Manifest now, store::read_manifest(fs_, shared_.folder));
    const store::Manifest& held = hold_.manifest();
    const bool same_database = now.database_id == held.database_id && now.secret == held.secret;
    const bool fits = now.generation == held.generation ? now == held : now.generation > held.generation;
    if ((same_database && fits) || VW_PLANT("engine.other_manifest_accepted")) return {};
    return damaged("the file is not the manifest that this database wrote");
  }

  Status check_segment(const store::SegmentEntry& entry, const store::Schema& schema) {
    const std::string name = store::file_name(store::FileKind::kSegment, entry.number);
    auto opened = Segment::open(fs_, shared_.folder, shared_.database_id, entry, schema, shared_.key);
    if (!opened.ok()) return name_file(name, opened.status());
    std::shared_ptr<Segment> segment = std::move(opened).value();
    const Reservation memory = shared_.budget->force(segment->memory_bytes());
    if (!VW_PLANT("engine.check_only_opens")) VW_TRY(name_file(name, segment->check_all(schema)));
    for (const auto& [field, number] : entry.graphs) {
      const std::string graph = store::file_name(store::FileKind::kGraph, number);
      const Status status = check_graph_file(shared_, segment, schema, field, number);
      if (!VW_PLANT("engine.graph_fault_ignored")) VW_TRY(name_file(graph, status));
    }
    return {};
  }

  // An open forgives a wrong header in the newest log if no group follows: a crash can leave that. In
  // a running database it is a fault, because the next open will not find the groups behind it.
  Status check_log_start(const LogPart& log) const {
    VW_ASSIGN(const auto file, fs_.open_read(join_path(shared_.folder, wal::log_name(log.number))));
    VW_ASSIGN(const uint64_t size, file->size());
    if (size < log.bytes) {
      return damaged("the file has " + std::to_string(size) + " bytes, but " + std::to_string(log.bytes) + " were written");
    }
    Bytes block(kBlockSize);
    VW_TRY(read_exact(*file, 0, block));
    const store::Manifest& manifest = hold_.manifest();
    const auto header = wal::parse_file_header(block, {manifest.database_id, manifest.secret}, log.number);
    if (header.state == wal::ParsedFileHeader::State::kValid || VW_PLANT("engine.log_header_not_checked")) return {};
    return damaged("the header is wrong: " + header.problem);
  }

  // The rules of the normal open. Everything up to the safe length was confirmed, so even a torn end
  // is a fault.
  Status check_logs() {
    const store::Manifest& manifest = hold_.manifest();
    if (hold_.logs().empty()) return {};
    for (const LogPart& log : hold_.logs()) VW_TRY(name_file(wal::log_name(log.number), check_log_start(log)));
    HeldLogs logs(fs_, hold_);
    const std::string last = wal::log_name(hold_.logs().back().number);
    const std::string where = "the logs " + wal::log_name(hold_.logs().front().number) + " to " + last;
    uint64_t seq = manifest.flushed_seq;
    const auto apply = [&](const wal::GroupHeader& header, ByteSpan payload) -> Status {
      const std::string group = where + ": group " + std::to_string(header.group);
      if (header.first_seq != seq + 1) return damaged(group + " starts with a wrong request number");
      VW_TRY(for_each_request(payload, header.count, [](const Request&) { return Status(); }).with_context(group));
      seq += header.count;
      return {};
    };
    const wal::Identity identity{manifest.database_id, manifest.secret};
    VW_ASSIGN(const wal::LogReport report, wal::read_logs(logs, shared_.folder, identity, manifest.oldest_log,
                                                          manifest.first_group, manifest.durable_group, apply));
    if (!report.dropped_file.empty() && !VW_PLANT("engine.torn_log_accepted")) {
      return damaged(report.dropped_file + " is damaged at byte " + std::to_string(report.dropped_at));
    }
    if (seq != hold_.seq() && !VW_PLANT("engine.torn_log_accepted")) {
      return damaged(last + " ends with request " + std::to_string(seq) + ", expected " + std::to_string(hold_.seq()));
    }
    return {};
  }

  Shared& shared_;
  const FileHold& hold_;
  Fs& fs_;
};

}  // namespace

Status check_files(Shared& shared, const FileHold& hold) { return Checker(shared, hold).run(); }

Status check_ids(const Shared& shared, const Snapshot& snapshot) {
  if (VW_PLANT("engine.open_check_ignores_double_ids")) return {};
  const auto hash = [&](std::string_view id) { return siphash(as_bytes(id), shared.key); };
  for (const auto& [name, view] : snapshot.collections) {
    VisibleRows rows{name, {}, snapshot.seq};
    for (const auto& source : view->sources) rows.sources.push_back(source.get());
    // As for a merge: deletes must still have room.
    const auto lines = find_double_ids(rows, hash, *shared.budget, shared.options.memory_budget / 64);
    if (!lines.ok()) return lines.status().with_context("every file is good, but the search for ids that are visible twice was left out");
    if (!lines->empty()) return damaged(lines->front());
  }
  return {};
}

Status check_graph_file(const Shared& shared, std::shared_ptr<Segment>& segment, const store::Schema& schema, uint32_t field, uint64_t number) {
  Fs& fs = shared.env.fs;
  const auto of_schema = std::ranges::find(schema.vectors, field, &store::VectorField::id);
  if (segment != nullptr && of_schema != schema.vectors.end()) {
    VW_ASSIGN(segment, segment->with_graph(fs, shared.folder, field, number));
    return check_graph_answers(*segment, *of_schema);
  }
  if (VW_PLANT("engine.unused_graph_not_checked")) return {};
  const std::string name = store::file_name(store::FileKind::kGraph, number);
  VW_ASSIGN(auto file, fs.open_read(join_path(shared.folder, name)));
  VW_ASSIGN(const auto container, store::ContainerReader::open(std::move(file), {store::FileKind::kGraph, shared.database_id, number}));
  return container.check_all();
}

}  // namespace vw
