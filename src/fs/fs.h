// The only way to reach the disk, the clock and random numbers.
// Promise: everything above this interface behaves the same on the real disk and on the
// simulated one, so tests can cut the power at any point.
// There is no mmap, no append and no truncate here, on purpose (docs/DECISIONS.md D13).
// Design: docs/DESIGN.md sections 1 ("Sync"), 6 and 13.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/status.h"

namespace vw {

// Every file starts its groups and headers on this boundary.
inline constexpr uint64_t kBlockSize = 4096;

enum class SyncKind {
  kData,      // log files: content and size
  kFull,      // other files
};

class File {
 public:
  virtual ~File() = default;
  // Reads up to out.size() bytes. Fewer bytes mean that the file ends there.
  virtual Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) = 0;
  // Writes all bytes or returns an error. After an error, any part may have been written.
  virtual Status write_at(uint64_t offset, ByteSpan bytes) = 0;
  // Returns ok only when the content is safe from a power cut. Never call it again after an error.
  // A failure is always kIoError, also for a full disk: the data may already be gone, and a second
  // sync can report a false success. The caller must stop.
  virtual Status sync(SyncKind kind) = 0;
  virtual Result<uint64_t> size() = 0;
};

// Holding this object means owning the folder.
class FolderLock {
 public:
  virtual ~FolderLock() = default;
};

class Fs {
 public:
  virtual ~Fs() = default;

  // The file must not exist yet. An existing name is kAlreadyExists.
  virtual Result<std::unique_ptr<File>> create(const std::string& path) = 0;
  // Only for MANIFEST.tmp: an existing file is emptied.
  virtual Result<std::unique_ptr<File>> create_or_replace(const std::string& path) = 0;
  virtual Result<std::unique_ptr<File>> open_read(const std::string& path) = 0;
  // Atomic. It replaces `to` if that exists. Not safe from a power cut before sync_folder.
  virtual Status rename(const std::string& from, const std::string& to) = 0;
  virtual Status remove(const std::string& path) = 0;
  // Names of the files in a folder, sorted. A missing folder is kNotFound.
  virtual Result<std::vector<std::string>> list(const std::string& folder) = 0;
  // Creates one folder with mode 0700. An existing folder is fine if it belongs to this user and
  // nobody else can write to it.
  virtual Status create_folder(const std::string& folder) = 0;
  // Makes created, renamed and removed names in this folder safe from a power cut.
  virtual Status sync_folder(const std::string& folder) = 0;
  virtual Result<uint64_t> free_space(const std::string& folder) = 0;

  // Takes <folder>/LOCK and writes `note` into it. If another process holds it, the error is
  // kLocked and its message contains that process's note.
  virtual Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) = 0;
};

class Clock {
 public:
  virtual ~Clock() = default;
  virtual uint64_t wall_ms() = 0;       // since 1970; it can jump
  virtual uint64_t steady_ms() = 0;     // only goes forward
};

class Random {
 public:
  virtual ~Random() = default;
  virtual void fill(std::span<uint8_t> out) = 0;
};

// What the engine gets from outside.
struct Env {
  Fs& fs;
  Clock& clock;
  Random& random;
};

// The real machine.
Env& real_env();

// "<folder>/<name>"
std::string join_path(const std::string& folder, const std::string& name);
// The part before the last slash; "." if there is none.
std::string parent_folder(const std::string& path);

// Reads exactly out.size() bytes. A shorter file is kDamaged.
Status read_exact(File& file, uint64_t offset, std::span<uint8_t> out);

}  // namespace vw
