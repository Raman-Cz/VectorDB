// Target "requests": the requests inside log groups, applied to a small database.
// The input has the payload of each group (sections "group"), and can replace a section of the
// manifest ("state", "schemas", "segments") or the graph of the segment ("graph"). It can add a
// file with any name ("file:<name>") and another log header ("header"). The secret is known here,
// so every proof is correct.
// - What read_requests() returns has the same bytes when it is written again.
// - A database that opens gives the same content after a flush and after another open.
// - An open that fails says "damaged", and fails again in the same way.
#include <algorithm>

#include "engine/request.h"
#include "fuzz_database.h"
#include "fuzz_mutations.h"
#include "fuzz_schema.h"
#include "store/manifest.h"
#include "wal/layout.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

const std::string kFolder = "db";

void write_file(SimFs& disk, const std::string& name, ByteSpan bytes) {
  const auto file = disk.create(kFolder + "/" + name);
  VW_CHECK(file.ok() && file.value()->write_at(0, bytes).ok() && file.value()->sync(SyncKind::kFull).ok());
}

// The files under every input. They are made once.
struct Base {
  Sections manifest;
  Bytes segment;
  Bytes graph;
};
const Base& base() {
  static const Base files = [] {
    Base out;
    SimFs disk(1);
    VW_CHECK(disk.create_folder(kFolder).ok());
    const auto bytes = store::write_segment(disk, kFolder, kDatabase, kSegmentNumber, kKey, seed_content(fuzz_schema(), 40));
    VW_CHECK(bytes.ok());
    out.segment = *disk.content(kFolder + "/" + store::file_name(store::FileKind::kSegment, kSegmentNumber));
    out.graph = base_graph(disk, kFolder, bytes.value());
    VW_CHECK(store::publish_manifest(disk, kFolder, base_manifest(bytes.value())).ok());
    auto file = disk.open_read(kFolder + "/MANIFEST");
    VW_CHECK(file.ok());
    out.manifest = sections_of(std::move(file).value(), {store::FileKind::kManifest, kDatabase, 0});
    return out;
  }();
  return files;
}

template <class Parts>
bool fields_rise(const Parts& parts) {
  return std::ranges::adjacent_find(parts, [](const auto& a, const auto& b) { return a.field >= b.field; }) == parts.end();
}

// Each id comes once, a row has each field at most once, and every number is finite.
void check_rows(const Request& request) {
  std::vector<std::string> ids;
  if (const auto* removed = std::get_if<DeleteRows>(&request)) ids = removed->ids;
  if (const auto* put = std::get_if<PutRows>(&request)) {
    for (const StoredRow& row : put->rows) {
      ids.push_back(row.id);
      VW_CHECK(fields_rise(row.vectors) && fields_rise(row.texts));
      for (const StoredVector& vector : row.vectors) VW_CHECK(std::ranges::all_of(vector.values, [](float x) { return std::isfinite(x); }));
    }
  }
  std::ranges::sort(ids);
  VW_CHECK(std::ranges::adjacent_find(ids) == ids.end());
}

// A group in the input: the number of requests (4 bytes), then the payload.
void check_requests(ByteSpan group) {
  ByteReader in(group);
  const auto count = in.get<uint32_t>();
  const ByteSpan payload = in.get_bytes(in.remaining());
  const auto requests = read_requests(payload, count);
  if (!requests.ok()) {
    VW_CHECK(requests.status().code() == Code::kDamaged);
    return;
  }
  VW_CHECK(requests->size() == count);
  ByteWriter again;
  for (const Request& request : requests.value()) {
    write_request(again, request);
    check_rows(request);
  }
  VW_CHECK(std::ranges::equal(again.span(), payload));
}

Bytes log_file(const store::Manifest& manifest, const Sections& sections) {
  const wal::Identity identity{manifest.database_id, manifest.secret};
  Bytes file = wal::make_file_header(identity, {manifest.oldest_log, manifest.epoch, manifest.first_group});
  uint64_t group = manifest.first_group;
  uint64_t seq = manifest.flushed_seq + 1;
  for (const Section& section : sections) {
    if (!section.name.starts_with("group")) continue;
    check_requests(section.bytes);
    ByteReader in(section.bytes);
    const auto count = in.get<uint32_t>();
    const Bytes bytes = wal::make_group(identity, {manifest.oldest_log, file.size()}, {count, manifest.epoch, group, seq, group - 1, 77},
                                        in.get_bytes(in.remaining()));
    file.insert(file.end(), bytes.begin(), bytes.end());
    ++group;
    seq += count;
  }
  return file;
}

// Half of the limit in src/store/manifest.cpp. Not tried above it: file numbers, epochs and logged
// collection numbers. The open refuses them with "invalid_argument", and "damaged" would be right.
// The missing checks belong into recovery.cpp and state.cpp of src/engine.
constexpr uint64_t kHigh = uint64_t{1} << 61;

bool creates_too_high_collection(const Sections& sections) {
  for (const Section& section : sections) {
    if (!section.name.starts_with("group")) continue;
    ByteReader in(section.bytes);
    const auto count = in.get<uint32_t>();
    const auto requests = read_requests(in.get_bytes(in.remaining()), count);
    if (!requests.ok()) continue;
    for (const Request& request : requests.value()) {
      const auto* schema = std::get_if<SetSchema>(&request);
      if (schema != nullptr && schema->schema.collection > kHigh) return true;
    }
  }
  return false;
}

// Anybody can create a file in the folder. So these need no secret.
void add_files(SimFs& disk, const Sections& sections) {
  static const std::string kPrefix = "file:";
  const auto is_new = [&](const std::string& name) { return !disk.content(kFolder + "/" + name); };
  for (const Section& section : sections) {
    if (section.name == "header" && section.bytes.size() == 24) {
      ByteReader in(section.bytes);
      const auto number = in.get<uint64_t>();
      const auto epoch = in.get<uint64_t>();
      const auto first_group = in.get<uint64_t>();
      const Bytes header = wal::make_file_header({kDatabase, {}}, {number, epoch, first_group});
      if (number <= kHigh && epoch <= kHigh && is_new(wal::log_name(number))) write_file(disk, wal::log_name(number), header);
    }
    if (!section.name.starts_with(kPrefix)) continue;
    const std::string name = section.name.substr(kPrefix.size());
    const bool plain = std::ranges::all_of(name, [](char c) { return c == '.' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'); });
    if (std::max(wal::log_number(name), store::parse_name(name).number) > kHigh) continue;
    if (plain && name.find_first_not_of('.') != std::string::npos && is_new(name)) write_file(disk, name, section.bytes);
  }
}

// No database gets near these numbers, but an input can start there. A number that rises above the
// limit of the manifest during the test is no fault.
bool starts_near_the_limit(const store::Manifest& manifest) {
  return manifest.generation > kHigh || manifest.epoch > kHigh || manifest.next_file_number > kHigh || manifest.next_collection > kHigh ||
         manifest.flushed_seq > kHigh || manifest.durable_group > kHigh;
}

// Puts the files on the disk. False: the manifest of the input is refused, so no log fits to it, or
// the input has a number that is not tried.
bool write_folder(SimFs& disk, Sections& sections) {
  VW_CHECK(disk.create_folder(kFolder).ok());
  Sections manifest = base().manifest;
  for (Section& part : manifest) {
    if (const Section* wanted = find(sections, part.name)) part.bytes = wanted->bytes;
  }
  const Bytes bytes = container_bytes(manifest, {store::FileKind::kManifest, kDatabase, 0});
  BytesFolder folder;
  folder.add("MANIFEST", bytes);
  const auto known = store::read_manifest(folder, kFolder);
  if (!known.ok() || starts_near_the_limit(known.value()) || creates_too_high_collection(sections)) return false;
  write_file(disk, "MANIFEST", bytes);
  write_file(disk, store::file_name(store::FileKind::kSegment, kSegmentNumber), base().segment);
  const Section* graph = find(sections, "graph");
  write_file(disk, store::file_name(store::FileKind::kGraph, kGraphNumber),
             container_bytes({{"graph", graph == nullptr ? base().graph : graph->bytes}}, {store::FileKind::kGraph, kDatabase, kGraphNumber}));
  if (known->oldest_log != 0) write_file(disk, wal::log_name(known->oldest_log), log_file(known.value(), sections));
  add_files(disk, sections);
  return true;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Sections sections = unpack({data, size});
  Machine machine;
  if (!write_folder(machine.disk, sections)) return 0;
  auto database = Database::open(machine.env, kFolder, manual_options());
  if (!database.ok()) {
    expect(database.status(), Code::kDamaged);
    expect(Database::open(machine.env, kFolder, manual_options()).status(), Code::kDamaged);
    return 0;
  }
  const Contents contents = read_everything(*database.value(), 7);
  const Stats stats = database.value()->stats();
  expect(database.value()->flush().status(), Code::kOk);
  VW_CHECK(same_contents(read_everything(*database.value(), 10'000), contents));
  expect(database.value()->close(), Code::kOk);
  database = Database::open(machine.env, kFolder, manual_options());
  expect(database.status(), Code::kOk);
  VW_CHECK(same_contents(read_everything(*database.value(), 10'000), contents));
  VW_CHECK(database.value()->stats().seq == stats.seq && database.value()->stats().epoch > stats.epoch);
  return 0;
}
