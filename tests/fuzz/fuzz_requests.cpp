// Target "requests": the requests inside log groups, applied to a small database.
// The input has the payload of each group (sections "group"), and can replace a section of the
// manifest ("state", "schemas", "segments"). The secret is known here, so every proof is correct.
// - What read_requests() returns has the same bytes when it is written again.
// - A database that opens gives the same content after a flush and after another open.
// - An open that fails says "damaged", and fails again in the same way.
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
};
const Base& base() {
  static const Base files = [] {
    Base out;
    SimFs disk(1);
    VW_CHECK(disk.create_folder(kFolder).ok());
    const auto bytes = store::write_segment(disk, kFolder, kDatabase, kSegmentNumber, kKey, seed_content(fuzz_schema(), 40));
    VW_CHECK(bytes.ok());
    out.segment = *disk.content(kFolder + "/" + store::file_name(store::FileKind::kSegment, kSegmentNumber));
    VW_CHECK(store::publish_manifest(disk, kFolder, base_manifest(bytes.value())).ok());
    auto file = disk.open_read(kFolder + "/MANIFEST");
    VW_CHECK(file.ok());
    out.manifest = sections_of(std::move(file).value(), {store::FileKind::kManifest, kDatabase, 0});
    return out;
  }();
  return files;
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
  for (const Request& request : requests.value()) write_request(again, request);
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

// Puts the files on the disk. False: the manifest of the input is refused, so no log fits to it.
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
  if (!known.ok()) return false;
  write_file(disk, "MANIFEST", bytes);
  write_file(disk, store::file_name(store::FileKind::kSegment, kSegmentNumber), base().segment);
  if (known->oldest_log != 0) write_file(disk, wal::log_name(known->oldest_log), log_file(known.value(), sections));
  // Files with the highest numbers. A real folder never has them, but anybody can create a file.
  if (find(sections, "last log") != nullptr) write_file(disk, wal::log_name(UINT64_MAX), {});
  if (find(sections, "last segment") != nullptr) write_file(disk, store::file_name(store::FileKind::kSegment, UINT64_MAX), {});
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
