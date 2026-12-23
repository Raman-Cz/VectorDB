// Manifest, format version 1: a container (container.cpp) of kind 1 and number 0. The header of
// the container holds the database id. Integers are little-endian. A list starts with its count
// in 8 bytes. The sections:
//
// | Section  | Content                                                                          |
// |----------|----------------------------------------------------------------------------------|
// | state    | 16 secret bytes, then 10 numbers of 8 bytes: generation, epoch, next file number,|
// |          | next collection number, flushed seq, oldest log, first group, durable group,     |
// |          | purge started, purge completed                                                   |
// | schemas  | a list of schemas in the form of schema.cpp                                      |
// | segments | a list of segments, each in the form of the next table                           |
//
// | Bytes | Field           | Rule                                                               |
// |-------|-----------------|--------------------------------------------------------------------|
// | 8     | file number     |                                                                    |
// | 8     | collection      | the number of a stored schema                                      |
// | 4     | rows            | R                                                                  |
// | 8     | file size       | must be the size of the file at an open                            |
// | 8     | graph count     |                                                                    |
// | 12    | each graph      | 4 bytes field number, 8 bytes file number. Field numbers rise      |
// | 8     | oldest mark     | wall clock in ms, 0 without marks                                  |
// | 8     | mark count      | M, at most R                                                       |
// | n     | marks           | the shorter form: M row numbers of 4 bytes, rising, if 4 * M is at |
// |       |                 | most ceil(R / 8). Otherwise ceil(R / 8) bytes with one bit for     |
// |       |                 | each row, lowest bit first. Marks never cost more than that        |
#include "store/manifest.h"

#include <algorithm>
#include <bit>
#include <set>
#include <string_view>

#include "base/plant.h"

namespace vw::store {
namespace {

const std::string kState = "state";
const std::string kSchemas = "schemas";
const std::string kSegments = "segments";
// The shortest stored forms. A count can then never ask for more memory than the file has bytes.
constexpr uint64_t kMinSchemaBytes = 52;
constexpr uint64_t kMinSegmentBytes = 52;
constexpr uint64_t kGraphBytes = 12;

// The numbers of a database only rise. With a million changes in each second, it needs 146,000 years
// to get here. So a higher number comes from a hostile file, and the next one could wrap to 0.
constexpr uint64_t kHighestNumber = uint64_t{1} << 62;

uint64_t bit_bytes(uint64_t rows) { return (rows + 7) / 8; }
bool stored_as_bits(uint64_t marks, uint64_t rows) { return marks * sizeof(uint32_t) > bit_bytes(rows); }

struct Collection {
  explicit Collection(const Schema& schema) : next_field_id(schema.next_field_id) {
    for (const TextField& field : schema.texts) without_graph.insert(field.id);
    for (const IndexedField& field : schema.fields) without_graph.insert(field.id);
  }
  // True for a vector field, and for a number that was given out once and is not in the schema now.
  bool may_have_graph(uint32_t field) const { return field != 0 && field < next_field_id && !without_graph.contains(field); }
  uint32_t next_field_id;
  std::set<uint32_t> without_graph;
};

Status check_marks(const SegmentEntry& segment) {
  if (VW_PLANT("store.manifest_marks_not_checked")) return {};
  if (std::ranges::adjacent_find(segment.marks, std::ranges::greater_equal()) != segment.marks.end()) {
    return invalid("the marks do not rise");
  }
  if (!segment.marks.empty() && segment.marks.back() >= segment.row_count) return invalid("a mark names a row that does not exist");
  if (segment.marks.empty() && segment.oldest_mark_ms != 0) return invalid("there is a time of the oldest mark, but no mark");
  return {};
}

// --- Stored form ---

Bytes state_section(const Manifest& m) {
  ByteWriter out;
  out.put_bytes(m.secret);
  for (const uint64_t number : {m.generation, m.epoch, m.next_file_number, m.next_collection, m.flushed_seq, m.oldest_log,
                                m.first_group, m.durable_group, m.purge_started, m.purge_completed}) {
    out.put(number);
  }
  return out.take();
}

Status read_state(ByteSpan bytes, Manifest& m) {
  ByteReader in(bytes);
  std::ranges::copy(in.get_bytes(m.secret.size()), m.secret.begin());
  for (uint64_t* number : {&m.generation, &m.epoch, &m.next_file_number, &m.next_collection, &m.flushed_seq, &m.oldest_log,
                           &m.first_group, &m.durable_group, &m.purge_started, &m.purge_completed}) {
    *number = in.get<uint64_t>();
  }
  return in.at_end() ? Status() : damaged("the section state has a wrong length");
}

void write_marks(ByteWriter& out, const SegmentEntry& segment) {
  out.put(uint64_t{segment.marks.size()});
  if (!stored_as_bits(segment.marks.size(), segment.row_count)) {
    for (const uint32_t mark : segment.marks) out.put(mark);
    return;
  }
  Bytes bits(bit_bytes(segment.row_count), 0);
  for (const uint32_t mark : segment.marks) bits[mark / 8] = static_cast<uint8_t>(bits[mark / 8] | (1U << (mark % 8)));
  out.put_bytes(bits);
}

// False: the bytes do not hold what the count says.
bool read_marks(ByteReader& in, SegmentEntry& segment) {
  const auto count = in.get<uint64_t>();
  if (count > segment.row_count) return false;
  if (!stored_as_bits(count, segment.row_count)) {
    const ByteSpan bytes = in.get_bytes(count * sizeof(uint32_t));
    if (!in.ok()) return false;
    segment.marks.resize(count);
    if (count > 0) std::memcpy(segment.marks.data(), bytes.data(), bytes.size());
    return true;
  }
  const ByteSpan bits = in.get_bytes(bit_bytes(segment.row_count));
  uint64_t found = 0;
  for (const uint8_t byte : bits) found += static_cast<uint64_t>(std::popcount(byte));
  if (!in.ok() || found != count) return false;
  segment.marks.reserve(count);
  for (size_t i = 0; i < bits.size(); ++i) {
    for (uint32_t byte = bits[i]; byte != 0; byte &= byte - 1) {
      segment.marks.push_back(static_cast<uint32_t>(i * 8) + static_cast<uint32_t>(std::countr_zero(byte)));
    }
  }
  return true;
}

Bytes segments_section(const Manifest& manifest) {
  ByteWriter out;
  out.put(uint64_t{manifest.segments.size()});
  for (const SegmentEntry& segment : manifest.segments) {
    out.put(segment.number);
    out.put(segment.collection);
    out.put(segment.row_count);
    out.put(segment.bytes);
    out.put(uint64_t{segment.graphs.size()});
    for (const auto& [field, number] : segment.graphs) {
      out.put(field);
      out.put(number);
    }
    out.put(segment.oldest_mark_ms);
    write_marks(out, segment);
  }
  return out.take();
}

Status read_segments(ByteSpan bytes, Manifest& manifest) {
  ByteReader in(bytes);
  const uint64_t count = in.get_count(kMinSegmentBytes);
  for (uint64_t i = 0; i < count; ++i) {
    const std::string name = "stored segment " + std::to_string(i);
    SegmentEntry& segment = manifest.segments.emplace_back();
    segment.number = in.get<uint64_t>();
    segment.collection = in.get<uint64_t>();
    segment.row_count = in.get<uint32_t>();
    segment.bytes = in.get<uint64_t>();
    const uint64_t graphs = in.get_count(kGraphBytes);
    for (uint64_t g = 0; g < graphs; ++g) {
      const auto field = in.get<uint32_t>();
      const auto number = in.get<uint64_t>();
      if (!segment.graphs.empty() && segment.graphs.rbegin()->first >= field) return damaged(name + ": its graphs do not rise");
      segment.graphs.emplace(field, number);
    }
    segment.oldest_mark_ms = in.get<uint64_t>();
    if (!read_marks(in, segment)) return damaged(name + " is incomplete, or its number of marks is wrong");
  }
  return in.at_end() ? Status() : damaged("the section segments has a wrong length");
}

Result<Manifest> read_checked(std::unique_ptr<File> file) {
  VW_ASSIGN(const ContainerReader reader, ContainerReader::open_manifest(std::move(file)));
  Manifest manifest;
  manifest.database_id = reader.database_id();
  VW_ASSIGN(const Bytes state, reader.read(kState));
  VW_TRY(read_state(state, manifest));
  VW_ASSIGN(const Bytes schemas, reader.read(kSchemas));
  ByteReader in(schemas);
  const uint64_t count = in.get_count(kMinSchemaBytes);
  for (uint64_t i = 0; i < count; ++i) {
    VW_ASSIGN(Schema schema, read_schema(in));
    manifest.schemas.push_back(std::move(schema));
  }
  if (!in.at_end()) return damaged("the section schemas has a wrong length");
  VW_ASSIGN(const Bytes segments, reader.read(kSegments));
  VW_TRY(read_segments(segments, manifest));
  const Status rules = check_manifest(manifest);
  if (!rules.ok()) return damaged("MANIFEST breaks a rule: " + rules.message());
  return manifest;
}

Status write_file(Fs& fs, const std::string& path, const Manifest& manifest) {
  VW_ASSIGN(auto file, fs.create_or_replace(path));
  ContainerWriter out(std::move(file), {FileKind::kManifest, manifest.database_id, 0});
  VW_TRY(out.add_section(kState, state_section(manifest)));
  ByteWriter schemas;
  schemas.put(uint64_t{manifest.schemas.size()});
  for (const Schema& schema : manifest.schemas) write_schema(schemas, schema);
  VW_TRY(out.add_section(kSchemas, schemas.span()));
  VW_TRY(out.add_section(kSegments, segments_section(manifest)));
  return out.finish();
}

// For errors after which nobody knows what is on the disk. A rename can report a full disk too, and
// the caller must not take that for "nothing happened, go on".
}  // namespace

Status check_manifest(const Manifest& manifest) {
  if (manifest.next_file_number == 0 || manifest.next_collection == 0) return invalid("a next number is 0");
  if (manifest.first_group == 0 || manifest.first_group - 1 > manifest.durable_group) {
    return invalid("the oldest log starts behind the highest synced group");
  }
  if (manifest.purge_completed > manifest.purge_started || manifest.purge_started > manifest.flushed_seq) {
    return invalid("the purge numbers are higher than the work that was done");
  }
  // Every other number is at most one above one of these.
  const uint64_t highest = std::max({manifest.generation, manifest.epoch, manifest.next_file_number, manifest.next_collection,
                                     manifest.flushed_seq, manifest.durable_group});
  if (highest > kHighestNumber && !VW_PLANT("store.manifest_numbers_not_limited")) {
    return invalid("no database reaches the number " + std::to_string(highest));
  }
  std::map<uint64_t, Collection> collections;
  std::set<std::string_view> names;
  for (const Schema& schema : manifest.schemas) {
    VW_TRY(check_schema(schema));
    if (schema.collection >= manifest.next_collection) return invalid("a collection number is not below the next one");
    if (!collections.emplace(schema.collection, schema).second) return invalid("two collections have the same number");
    if (!names.insert(schema.name).second) return invalid("two collections have the same name");
  }
  std::set<uint64_t> files;
  const auto take = [&](uint64_t number) {
    return number != 0 && number < manifest.next_file_number && files.insert(number).second;
  };
  if (manifest.oldest_log != 0 && !take(manifest.oldest_log)) return invalid("the number of the oldest log is too high");
  for (const SegmentEntry& segment : manifest.segments) {
    const std::string name = "segment " + std::to_string(segment.number);
    if (!take(segment.number)) return invalid(name + ": its file number is 0, repeated or too high");
    const auto collection = collections.find(segment.collection);
    if (collection == collections.end()) return invalid(name + " belongs to an unknown collection");
    for (const auto& [field, number] : segment.graphs) {
      if (!take(number)) return invalid(name + ": the file number of a graph is 0, repeated or too high");
      if (!collection->second.may_have_graph(field)) {
        return invalid(name + ": a graph belongs to field " + std::to_string(field) + ", which never was a vector field");
      }
    }
    VW_TRY(check_marks(segment).with_context(name));
  }
  return {};
}

Result<Manifest> read_manifest(Fs& fs, const std::string& folder) {
  VW_ASSIGN(auto file, fs.open_read(join_path(folder, file_name(FileKind::kManifest, 0))));
  Result<Manifest> manifest = read_checked(std::move(file));
  if (manifest.status().code() == Code::kDamaged && VW_PLANT("store.damaged_manifest_is_empty")) return Manifest{};
  return manifest;
}

Status publish_manifest(Fs& fs, const std::string& folder, const Manifest& manifest) {
  VW_TRY(check_manifest(manifest));
  const std::string path = join_path(folder, file_name(FileKind::kManifest, 0));
  const std::string temporary = path + ".tmp";
  Status written = write_file(fs, temporary, manifest);
  // POSIX: after any other error than an I/O error, a rename has changed nothing.
  if (written.ok()) written = fs.rename(temporary, path);
  if (written.code() == Code::kResourceExhausted || written.code() == Code::kTooLarge) {
    static_cast<void>(fs.remove(temporary));  // if it stays, the next publish removes it first
  }
  VW_TRY(written);
  if (VW_PLANT("store.manifest_folder_not_synced")) return {};
  const Status synced = fs.sync_folder(folder);
  // The new manifest may be on the disk, so for the caller this is never only a full disk.
  if (synced.code() == Code::kResourceExhausted) return {Code::kIoError, synced.message()};
  return synced;
}

}  // namespace vw::store
