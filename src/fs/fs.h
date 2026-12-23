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
  // Is the LOCK file at the path of this lock still the file that we hold? If somebody has moved the
  // folder, or put another one in its place, the answer is an error that names the folder. After
  // that, every path into the folder leads to somebody else's files. A success needs no memory.
  virtual Status still_here() const = 0;
};

class Fs {
 public:
  virtual ~Fs() = default;

  // The file must not exist yet. An existing name is kAlreadyExists.
  virtual Result<std::unique_ptr<File>> create(const std::string& path) = 0;
  // Only for MANIFEST.tmp: an existing file is removed first, and then a new one is created. The old
  // file is never emptied in place, because it could be a second name of MANIFEST. After an error or
  // a crash, the old file can be gone.
  virtual Result<std::unique_ptr<File>> create_or_replace(const std::string& path) = 0;
  // The file can only be read. A name that is not a normal file (a pipe, a folder, a link) is
  // kDamaged, and the call never waits for one.
  virtual Result<std::unique_ptr<File>> open_read(const std::string& path) = 0;
  // Atomic for everybody who looks at the folder. It replaces `to` if that exists. Not safe from a
  // power cut before sync_folder: then `to` is the old or the new file, but `from` can be there or
  // not in both cases. If both names are one file, a rename does nothing and reports success.
  virtual Status rename(const std::string& from, const std::string& to) = 0;
  virtual Status remove(const std::string& path) = 0;
  // Names of the files and folders in a folder, sorted, with LOCK. A missing folder is kNotFound.
  virtual Result<std::vector<std::string>> list(const std::string& folder) = 0;
  // Creates one folder with mode 0700. An existing folder is fine if it belongs to this user and
  // nobody else can write to it. The folder above it must exist.
  virtual Status create_folder(const std::string& folder) = 0;
  // Only an empty folder. One with content is kIoError, and nothing changes. The engine calls this
  // when it could not make the name of a new folder safe (docs/DESIGN.md section 7).
  virtual Status remove_folder(const std::string& folder) = 0;
  // Makes created, renamed and removed names in this folder safe from a power cut, and in no other
  // folder. A failure is kIoError as for File::sync, and it has the same meaning.
  virtual Status sync_folder(const std::string& folder) = 0;
  // A folder that is gone gives kIoError: the engine asks only about a folder that it has opened.
  virtual Result<uint64_t> free_space(const std::string& folder) = 0;
  // The name of a folder that stays right when the program changes its working folder: it starts at
  // the root, without links. Only the last part may be missing. Whoever keeps a name for longer than
  // one call needs it: with a name like "db", a later flush would write into another folder "db".
  virtual Result<std::string> full_path(const std::string& folder) { return folder; }  // a disk without a working folder

  // Takes <folder>/LOCK in an existing folder and writes `note` into it. If another process holds it, the error is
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
