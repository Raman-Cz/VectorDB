// The common form of every file except the log: a header, named sections, a footer, a tail.
// Promise: no byte reaches the caller before its checksum was checked, and a file with a wrong
// identity, version or unknown reader flag is refused.
// Design: docs/DESIGN.md section 6. The byte layout is the table at the top of container.cpp.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/status.h"
#include "fs/fs.h"

namespace vw::store {

inline constexpr uint32_t kFormatVersion = 1;
inline constexpr uint64_t kChunkSize = 64 * 1024;  // one checksum for each chunk
inline constexpr uint64_t kMaxSectionName = 128;
// Keeps the footer of a hostile file small, whatever size the file claims.
inline constexpr uint64_t kMaxSections = 4096;
// A larger file is never written, and a file that claims more is refused before memory is taken.
inline constexpr uint64_t kMaxFileSize = uint64_t{16} << 30;      // segment and graph
inline constexpr uint64_t kMaxManifestSize = uint64_t{64} << 20;

using Id16 = std::array<uint8_t, 16>;

enum class FileKind : uint32_t { kManifest = 1, kSegment = 2, kGraph = 3 };

struct FileIdentity {
  FileKind kind;
  Id16 database_id;
  uint64_t number;  // 0 for the manifest
  friend bool operator==(const FileIdentity&, const FileIdentity&) = default;
};

// "<number>.seg" and "<number>.graph" with at least 8 digits, and back. Each number has exactly
// one accepted spelling. A name that is not ours gives number 0. The manifest has a fixed name.
std::string file_name(FileKind kind, uint64_t number);
struct ParsedName {
  FileKind kind;
  uint64_t number;
};
ParsedName parse_name(const std::string& name);

// The database that wrote this file, if its header is whole.
std::optional<Id16> database_id_of_file(File& file);

// Writes sections one after the other, so a large file never has to be in memory as a whole.
// After the first error every later call returns that error, and the disk is not touched again. The
// file can look complete then, but it is not safe: only a file that a manifest names is live.
// Bytes that would make the file larger than its limit are kTooLarge, and are not written.
// The writer never deletes the file: after a failed sync the engine must not delete anything.
class ContainerWriter {
 public:
  ContainerWriter(std::unique_ptr<File> file, const FileIdentity& identity);
  // Starts a section on a 64-byte boundary. Names are unique in a file and at most 128 bytes.
  Status begin_section(const std::string& name);
  Status append(ByteSpan bytes);
  Status add_section(const std::string& name, ByteSpan bytes);
  // Writes header, footer and tail, and then syncs once. The file is complete and safe only after
  // this returns ok. After a power cut before that, a file can have a valid tail and a torn body.
  // It then opens, and check_all() and each read of a torn part are kDamaged.
  Status finish();
  uint64_t size() const { return offset_; }

 private:
  struct Section {
    std::string name;
    uint64_t offset;
    uint64_t length;
  };
  Status keep(Status status);  // remembers the first error
  Status ready() const;
  Status check_room(uint64_t body_bytes, uint64_t footer_bytes) const;
  Status add_to_body(ByteSpan bytes);
  Status pad_body();
  Status write_chunks(ByteSpan bytes);
  Status write_end();
  std::unique_ptr<File> file_;
  FileIdentity identity_;
  Status first_error_;
  bool finished_ = false;
  std::vector<Section> sections_;
  std::vector<uint32_t> chunk_checksums_;
  Bytes buffer_;            // bytes that wait for a full chunk
  uint64_t offset_;         // logical end of the file, buffer included
  uint64_t section_list_;  // bytes of the section list in the footer, as far as it is known
};

class ContainerReader {
 public:
  // Reads and checks header, tail and footer. Does not read the sections, so a file that opens can
  // still have a damaged body. A size above the limit of its kind is kDamaged before any memory is
  // taken. The memory of all sections together is never more than the size of the file.
  static Result<ContainerReader> open(std::unique_ptr<File> file, const FileIdentity& expected);
  // For the manifest only. It is the file that says which database this is, so its id cannot be
  // compared with anything. All other checks are the same.
  static Result<ContainerReader> open_manifest(std::unique_ptr<File> file);
  const Id16& database_id() const { return layout_->identity.database_id; }

  // A reader without a file knows what is in it, but it cannot read: a process may have only 256
  // files open. with_file() gives a reader for the same file, opened again. It checks nothing, and
  // it needs no check: each read compares the bytes with the checksums from the first open. Copies
  // share the file.
  bool has_file() const { return file_ != nullptr; }
  void close_file() { file_ = nullptr; }
  ContainerReader with_file(std::unique_ptr<File> file) const { return {layout_, std::move(file)}; }

  bool has(const std::string& name) const;
  std::vector<std::string> names() const;
  Result<uint64_t> length(const std::string& name) const;
  // The whole section, checked. A missing section is kDamaged.
  Result<Bytes> read(const std::string& name) const;
  // Reads into memory that the caller owns; out.size() must equal the length. After any error,
  // `out` holds zeros, also if the section is missing or `out` has the wrong size.
  Status read_into(const std::string& name, std::span<uint8_t> out) const;
  // A part of a section. Checks every chunk that it touches. Safe for many threads at once.
  Result<Bytes> read_part(const std::string& name, uint64_t offset, uint64_t length) const;
  // Reads every byte of the file once and checks it, header, footer and tail included.
  Status check_all() const;
  uint64_t file_size() const { return layout_->file_size; }

  // The bytes around `offset` that share its chunk: a read of them checks one chunk once.
  struct Range {
    uint64_t offset = 0;  // in the section
    uint64_t bytes = 0;
  };
  Result<Range> chunk_around(const std::string& section, uint64_t offset) const;

  // --- For salvage only. The code is in container_remains.cpp. ---
  // Opens also if header, tail or footer fail their checks, as long as the list of the sections can
  // be read. Each fault adds a text to `faults`. Every read still checks the chunks, so damaged bytes
  // are never given out. kDamaged: there is no usable list, or the header is whole and says that this
  // is another file.
  static Result<ContainerReader> open_damaged(std::unique_ptr<File> file, const FileIdentity& expected,
                                              std::vector<std::string>& faults);
  struct BadPart {
    uint64_t at = 0;  // position in the file
    uint64_t bytes = 0;
    std::vector<std::string> sections;  // that have bytes in this part
  };
  // Reads every chunk. Neighbours are one part. The parts rise by position.
  std::vector<BadPart> find_bad_parts() const;
  Result<uint64_t> position_of(const std::string& section) const;  // in the file

 private:
  struct Section {
    std::string name;
    uint64_t offset;
    uint64_t length;
    friend bool operator==(const Section&, const Section&) = default;
  };
  // Header, footer and tail. It never changes after the open.
  struct Layout {
    FileIdentity identity{};
    std::vector<Section> sections;           // in the order of the file
    std::map<std::string, size_t> by_name;  // position in `sections`
    std::vector<uint32_t> chunk_checksums;
    uint64_t body_size = 0;
    uint64_t file_size = 0;
    Status parse_footer(ByteSpan footer, uint64_t footer_at);
    friend bool operator==(const Layout&, const Layout&) = default;
  };
  ContainerReader(std::shared_ptr<const Layout> layout, std::shared_ptr<File> file)
      : layout_(std::move(layout)), file_(std::move(file)) {}
  // Reads and checks header, tail and footer of `file`.
  static Result<Layout> load(File& file, const FileIdentity& expected);
  static Result<Layout> load_damaged(File& file, const FileIdentity& expected, std::vector<std::string>& faults);
  Status with_name(const Status& status) const;
  Result<const Section*> find(const std::string& name) const;
  Status read_checked(uint64_t offset, std::span<uint8_t> out) const;
  Status read_chunk(uint64_t index, std::span<uint8_t> out) const;
  uint64_t chunk_length(uint64_t index) const;
  std::shared_ptr<const Layout> layout_;
  std::shared_ptr<File> file_;  // null after close_file()
};

}  // namespace vw::store
