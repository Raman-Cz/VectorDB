// The common form of every file except the log: a header, named sections, a footer, a tail.
// Promise: no byte reaches the caller before its checksum was checked, and a file with a wrong
// identity, version or unknown reader flag is refused.
// Design: docs/DESIGN.md section 6.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/status.h"
#include "fs/fs.h"

namespace vw::store {

inline constexpr uint32_t kFormatVersion = 1;
inline constexpr uint64_t kChunkSize = 64 * 1024;  // one checksum for each chunk

using Id16 = std::array<uint8_t, 16>;

enum class FileKind : uint32_t { kManifest = 1, kSegment = 2, kGraph = 3 };

struct FileIdentity {
  FileKind kind;
  Id16 database_id;
  uint64_t number;  // 0 for the manifest
};

// "<number>.seg" and "<number>.graph", and back. A name that is not ours gives number 0.
std::string file_name(FileKind kind, uint64_t number);
struct ParsedName {
  FileKind kind;
  uint64_t number;
};
ParsedName parse_name(const std::string& name);

// Writes sections one after the other, so a large file never has to be in memory as a whole.
class ContainerWriter {
 public:
  ContainerWriter(std::unique_ptr<File> file, const FileIdentity& identity);
  // Starts a section on a 64-byte boundary. Names are unique in a file and at most 128 bytes.
  Status begin_section(const std::string& name);
  Status append(ByteSpan bytes);
  Status add_section(const std::string& name, ByteSpan bytes);
  // Footer, tail, sync. The file is complete only after this returns ok.
  Status finish();
  uint64_t size() const { return offset_; }

 private:
  struct Section {
    std::string name;
    uint64_t offset;
    uint64_t length;
  };
  Status flush_buffer();
  std::unique_ptr<File> file_;
  std::vector<Section> sections_;
  std::vector<uint32_t> chunk_checksums_;
  Bytes buffer_;         // bytes that wait for a full chunk
  uint64_t offset_ = 0;  // logical end of the file, buffer included
};

class ContainerReader {
 public:
  // Reads and checks header, tail and footer. Does not read the sections.
  static Result<ContainerReader> open(std::unique_ptr<File> file, const FileIdentity& expected);

  bool has(const std::string& name) const;
  std::vector<std::string> names() const;
  Result<uint64_t> length(const std::string& name) const;
  // The whole section, checked. A missing section is kDamaged.
  Result<Bytes> read(const std::string& name) const;
  // Reads into memory that the caller owns; out.size() must equal the length.
  Status read_into(const std::string& name, std::span<uint8_t> out) const;
  // A part of a section. Checks every chunk that it touches. Safe for many threads at once.
  Result<Bytes> read_part(const std::string& name, uint64_t offset, uint64_t length) const;
  // Reads every byte of the file once and checks it.
  Status check_all() const;
  uint64_t file_size() const { return file_size_; }

 private:
  struct Section {
    std::string name;
    uint64_t offset;
    uint64_t length;
  };
  ContainerReader() = default;
  Result<const Section*> find(const std::string& name) const;
  Status read_checked(uint64_t offset, std::span<uint8_t> out) const;
  std::unique_ptr<File> file_;
  std::vector<Section> sections_;
  std::vector<uint32_t> chunk_checksums_;
  uint64_t body_size_ = 0;
  uint64_t file_size_ = 0;
};

}  // namespace vw::store
