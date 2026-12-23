// The real disk, for macOS and Linux.
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

#include <stdlib.h>
#if defined(__linux__)
#include <sys/random.h>
#endif

#include "base/plant.h"
#include "fs/fs.h"
#include "fs/look_lock.h"
#include "fs/posix_calls.h"

namespace vw {
namespace {

Status os_error(const std::string& what, int error) {
  Code code = Code::kIoError;
  if (error == ENOENT) code = Code::kNotFound;
  if (error == EEXIST) code = Code::kAlreadyExists;
  if (error == ENOSPC || error == EDQUOT) code = Code::kResourceExhausted;
  return {code, what + ": " + std::strerror(error)};
}

Result<std::string> real_path(const std::string& path) {
  char* found = ::realpath(path.c_str(), nullptr);
  if (found == nullptr) return os_error("find folder " + path, errno);
  const std::unique_ptr<char, decltype(&::free)> owner(found, &::free);
  return std::string(found);
}

// A failed sync is never "disk full, try again later": the system may already have dropped the data
// (delayed allocation reports a full disk here). kIoError makes the engine stop.
Status sync_error(const std::string& what, int error) {
  if (VW_PLANT("fs.sync_reports_full_disk")) return os_error("sync " + what, error);
  return {Code::kIoError, "sync " + what + ": " + std::strerror(error)};
}

// Runs a system call again while a signal interrupts it.
template <class Call>
auto retry(Call call) {
  decltype(call()) result;
  do {
    result = call();
  } while (result == -1 && errno == EINTR);
  return result;
}

// There is no fallback to a weaker call. If F_FULLFSYNC fails, a plain fsync could return
// success after the data was already lost.
int sync_descriptor(const PosixCalls& calls, int fd, SyncKind kind) {
#if defined(__APPLE__)
  static_cast<void>(kind);
  if (VW_PLANT("fs.weaker_sync_call")) return calls.fsync(fd);
  const bool weaker_after_error = VW_PLANT("fs.weaker_sync_after_error");
  const int result = retry([&] { return calls.fcntl(fd, F_FULLFSYNC); });
  return result == -1 && weaker_after_error ? calls.fsync(fd) : result;
#else
  if (kind == SyncKind::kData) return retry([&] { return calls.fdatasync(fd); });
  return retry([&] { return calls.fsync(fd); });
#endif
}

class Descriptor {
 public:
  Descriptor(const PosixCalls& calls, int fd) : calls_(calls), fd_(fd) {}
  Descriptor(Descriptor&& other) noexcept : calls_(other.calls_), fd_(std::exchange(other.fd_, -1)) {}
  Descriptor& operator=(Descriptor&&) = delete;
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  ~Descriptor() { reset(); }
  int get() const { return fd_; }
  // An error of close is not used: only a sync says that data is safe. A second close after an
  // error could close a file that another thread has just opened.
  void reset() {
    if (fd_ >= 0) calls_.close(fd_);
    fd_ = -1;
  }

 private:
  const PosixCalls& calls_;
  int fd_;
};

class PosixFile final : public File {
 public:
  PosixFile(const PosixCalls& calls, Descriptor fd, std::string path)
      : calls_(calls), fd_(std::move(fd)), path_(std::move(path)) {}

  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
    size_t done = 0;
    while (done < out.size()) {
      const auto n = retry([&] {
        return calls_.pread(fd_.get(), out.data() + done, std::min(out.size() - done, kMaxPiece),
                            static_cast<off_t>(offset + done));
      });
      if (n < 0) return os_error("read " + path_, errno);
      if (n == 0) break;
      done += static_cast<size_t>(n);
    }
    return done;
  }

  Status write_at(uint64_t offset, ByteSpan bytes) override {
    size_t done = 0;
    while (done < bytes.size()) {
      const auto n = retry([&] {
        return calls_.pwrite(fd_.get(), bytes.data() + done, std::min(bytes.size() - done, kMaxPiece),
                             static_cast<off_t>(offset + done));
      });
      if (n < 0) return os_error("write " + path_, errno);
      if (n == 0) return {Code::kIoError, "write " + path_ + ": no bytes were accepted"};
      done += static_cast<size_t>(n);
      if (VW_PLANT("fs.short_write_is_complete")) break;
    }
    return {};
  }

  Status sync(SyncKind kind) override {
    if (sync_descriptor(calls_, fd_.get(), kind) != -1) return {};
    const Status status = sync_error(path_, errno);
    return VW_PLANT("fs.sync_error_lost") ? Status() : status;
  }

  Result<uint64_t> size() override {
    struct stat info {};
    if (::fstat(fd_.get(), &info) != 0) return os_error("size of " + path_, errno);
    return static_cast<uint64_t>(info.st_size);
  }

 private:
  static constexpr size_t kMaxPiece = size_t{1} << 30;  // macOS refuses calls above 2 GiB
  const PosixCalls& calls_;
  Descriptor fd_;
  std::string path_;
};

// An fcntl lock belongs to the process, not to the file handle. The process can therefore take it
// twice without an error, and closing any handle of the file drops it. This table prevents both.
class LockTable {
 public:
  static LockTable& instance() {
    static LockTable table;
    return table;
  }
  std::mutex mutex;  // protects `held`
  std::map<std::pair<dev_t, ino_t>, pid_t> held;
};

class PosixLock final : public FolderLock {
 public:
  // Needs no memory: an exception here would leave an entry in the table without an owner.
  PosixLock(Descriptor fd, std::pair<dev_t, ino_t> key, std::string folder, std::string path) noexcept
      : fd_(std::move(fd)), key_(key), folder_(std::move(folder)), path_(std::move(path)) {}
  ~PosixLock() override {
    LockTable& table = LockTable::instance();
    std::lock_guard guard(table.mutex);
    // Both steps stay under the mutex, so no other thread sees the state between them. A close after
    // that would be a mistake: another thread may have taken the lock, and the close would drop it.
    fd_.reset();
    table.held.erase(key_);
  }

  // The number of the file cannot come back while we have it open.
  Status still_here() const override {
    struct stat now {};
    if (::lstat(path_.c_str(), &now) != 0) {
      if (errno != ENOENT && errno != ENOTDIR) return os_error("look at " + path_, errno);
      return {Code::kIoError, "the folder " + folder_ + " was moved or deleted while the database was open"};
    }
    if (std::pair(now.st_dev, now.st_ino) == key_ || VW_PLANT("fs.any_lock_file_is_ours")) return {};
    return {Code::kIoError, "another folder is now at " + folder_ + ", or it has a new LOCK file"};
  }

 private:
  Descriptor fd_;
  std::pair<dev_t, ino_t> key_;
  std::string folder_;
  std::string path_;
};

class PosixFs final : public Fs {
 public:
  explicit PosixFs(const PosixCalls& calls) : calls_(calls) {}

  Result<std::unique_ptr<File>> create(const std::string& path) override {
    return open_file(path, O_RDWR | O_CREAT | O_EXCL, "create ");
  }
  // The old file is never emptied in place. After a crash in a rename, `path` can be a second name
  // of the file that it was renamed to, and emptying it would destroy that file.
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    if (VW_PLANT("fs.replace_empties_in_place")) return open_file(path, O_RDWR | O_CREAT | O_TRUNC, "create ");
    if (calls_.unlink(path.c_str()) != 0 && errno != ENOENT) return os_error("remove " + path, errno);
    return create(path);
  }
  // Something else in the place of a file (a pipe, a folder, a link) is kDamaged. kNotFound would be
  // wrong, because the engine would then start a new database. kIoError would blame the drive.
  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    // Without O_NONBLOCK, the open of a named pipe waits until somebody writes into it. The flag
    // changes nothing for a normal file.
    const int wait = VW_PLANT("fs.open_waits_for_a_pipe") ? 0 : O_NONBLOCK;
    Descriptor fd(calls_, retry([&] { return calls_.open(path.c_str(), O_RDONLY | wait | O_CLOEXEC | O_NOFOLLOW, 0); }));
    const int error = fd.get() < 0 ? errno : 0;
    const bool link_or_socket = error == ELOOP || error == EOPNOTSUPP || error == ENXIO;
    if (error != 0 && !link_or_socket) return os_error("open " + path, error);
    struct stat info {};
    if (error == 0 && ::fstat(fd.get(), &info) != 0) return os_error("open " + path, errno);
    if (error != 0 || !S_ISREG(info.st_mode)) return damaged(path + " is not a normal file");
    return std::unique_ptr<File>(std::make_unique<PosixFile>(calls_, std::move(fd), path));
  }
  Status rename(const std::string& from, const std::string& to) override {
    if (calls_.rename(from.c_str(), to.c_str()) != 0) return os_error("rename " + from, errno);
    return {};
  }
  Status remove(const std::string& path) override {
    if (calls_.unlink(path.c_str()) != 0) return os_error("remove " + path, errno);
    return {};
  }

  Result<std::vector<std::string>> list(const std::string& folder) override {
    std::unique_ptr<DIR, int (*)(DIR*)> dir(::opendir(folder.c_str()), &::closedir);
    if (dir == nullptr) return os_error("list " + folder, errno);
    std::vector<std::string> names;
    while (true) {
      errno = 0;  // the end of the folder and an error both give a null pointer
      const dirent* entry = calls_.readdir(dir.get());
      if (entry == nullptr) break;
      const std::string name = entry->d_name;
      if (name != "." && name != "..") names.push_back(name);
    }
    const int error = errno;
    if (error != 0 && !VW_PLANT("fs.list_error_lost")) return os_error("list " + folder, error);
    std::sort(names.begin(), names.end());
    return names;
  }

  Status create_folder(const std::string& folder) override {
    if (::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST) return os_error("create folder " + folder, errno);
    struct stat info {};
    if (::stat(folder.c_str(), &info) != 0) return os_error("open folder " + folder, errno);
    if (!S_ISDIR(info.st_mode)) return {Code::kInvalidArgument, folder + " is a file, not a folder"};
    // Whoever can write to the folder can replace our files. We refuse instead of changing the
    // mode, because the folder existed before us. A link to a folder of the same user is fine.
    if (info.st_uid != ::geteuid()) return {Code::kInvalidArgument, folder + " belongs to another user"};
    if ((info.st_mode & 022) != 0) {
      return {Code::kInvalidArgument, folder + " can be changed by other users; run: chmod go-w " + folder};
    }
    return {};
  }

  Status remove_folder(const std::string& folder) override {
    if (::rmdir(folder.c_str()) != 0) return os_error("remove folder " + folder, errno);
    return {};
  }

  Status sync_folder(const std::string& folder) override {
    const Descriptor fd(calls_, retry([&] { return calls_.open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0); }));
    if (fd.get() < 0) return os_error("open folder " + folder, errno);
    if (VW_PLANT("fs.folder_sync_left_out")) return {};
    if (sync_descriptor(calls_, fd.get(), SyncKind::kFull) == -1) return sync_error("folder " + folder, errno);
    return {};
  }

  Result<uint64_t> free_space(const std::string& folder) override {
    struct statvfs info {};
    if (::statvfs(folder.c_str(), &info) != 0) {
      // The folder was there at open. If it is gone, that is a fault of the disk and no wrong name.
      const Status error = os_error("free space of " + folder, errno);
      return error.code() == Code::kNotFound ? Status(Code::kIoError, error.message()) : error;
    }
    return static_cast<uint64_t>(info.f_bavail) * info.f_frsize;
  }

  Result<std::string> full_path(const std::string& folder) override {
    if (VW_PLANT("fs.path_stays_relative")) return folder;
    Result<std::string> real = real_path(folder);
    if (real.ok() || real.status().code() != Code::kNotFound) return real;
    VW_ASSIGN(const std::string parent, real_path(parent_folder(folder)));
    return join_path(parent, folder.substr(folder.rfind('/') + 1));  // without a slash: rfind gives npos, npos + 1 is 0
  }

  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    const std::string path = join_path(folder, "LOCK");
    LockTable& table = LockTable::instance();
    std::lock_guard guard(table.mutex);
    // Look the file up before opening it: closing a second handle would drop our own lock.
    struct stat before {};
    if (::stat(path.c_str(), &before) == 0) {
      auto it = table.held.find({before.st_dev, before.st_ino});
      if (it != table.held.end() && it->second == ::getpid()) {
        return Status(Code::kLocked, folder + " is already open in this process");
      }
    }
    // See look_lock.h: this lock changes nothing on the disk. Without a LOCK file there is no owner.
    const bool only_look = (note == kLookNote && !VW_PLANT("fs.look_lock_writes")) || (note.empty() && VW_PLANT("fs.empty_note_only_looks"));
    // O_NONBLOCK: an open for reading waits for ever if LOCK is a pipe. It means nothing for a file.
    const int no_wait = VW_PLANT("fs.look_lock_waits_for_pipe") ? 0 : O_NONBLOCK;
    const int flags = (only_look ? O_RDONLY : O_RDWR | O_CREAT) | no_wait;
    Descriptor fd(calls_, retry([&] { return calls_.open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW, 0600); }));
    if (fd.get() < 0) return os_error("open " + path, errno);
    struct stat info {};
    if (::fstat(fd.get(), &info) != 0) return os_error("open " + path, errno);
    // The note is written into it. Another name for the same file (a hard link) is allowed: only the
    // owner can write to this folder, and a copy made of hard links must not stop the database.
    if (!S_ISREG(info.st_mode)) return Status(Code::kIoError, path + " is not a normal file");
    struct flock range {};
    range.l_type = static_cast<short>(only_look ? F_RDLCK : F_WRLCK);
    range.l_whence = SEEK_SET;
    if (retry([&] { return ::fcntl(fd.get(), F_SETLK, &range); }) == -1) {
      if (errno != EACCES && errno != EAGAIN) return os_error("lock " + path, errno);
      char owner[256] = {};
      static_cast<void>(retry([&] { return ::pread(fd.get(), owner, sizeof owner - 1, 0); }));
      return Status(Code::kLocked, folder + " is open in another process (" + owner + ")");
    }
    if (!only_look && ::ftruncate(fd.get(), 0) != 0) return os_error("write " + path, errno);
    if (!only_look && retry([&] { return ::pwrite(fd.get(), note.data(), note.size(), 0); }) == -1) {
      return os_error("write " + path, errno);
    }
    const std::pair key{info.st_dev, info.st_ino};
    std::string own_folder = folder;  // copies can fail, so they come before the entry
    std::string own_path = path;
    const auto entry = table.held.insert_or_assign(key, ::getpid()).first;
    std::unique_ptr<FolderLock> owner(new (std::nothrow) PosixLock(std::move(fd), key, std::move(own_folder), std::move(own_path)));
    if (owner == nullptr) {  // an entry without an owner would block the folder for ever
      table.held.erase(entry);
      return Status(Code::kResourceExhausted, "lock " + folder + ": out of memory");
    }
    return owner;
  }

 private:
  Result<std::unique_ptr<File>> open_file(const std::string& path, int flags, const char* what) {
    Descriptor fd(calls_, retry([&] { return calls_.open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW, 0600); }));
    if (fd.get() < 0) return os_error(what + path, errno);
    return std::unique_ptr<File>(std::make_unique<PosixFile>(calls_, std::move(fd), path));
  }

  const PosixCalls& calls_;
};


class RealClock final : public Clock {
 public:
  uint64_t wall_ms() override { return ms(std::chrono::system_clock::now().time_since_epoch()); }
  uint64_t steady_ms() override { return ms(std::chrono::steady_clock::now().time_since_epoch()); }

 private:
  template <class Duration>
  static uint64_t ms(Duration d) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(d).count());
  }
};

class RealRandom final : public Random {
 public:
  void fill(std::span<uint8_t> out) override {
#if defined(__linux__)
    size_t done = 0;
    while (done < out.size()) {
      const auto n = ::getrandom(out.data() + done, out.size() - done, 0);
      if (n > 0) done += static_cast<size_t>(n);
    }
#else
    ::arc4random_buf(out.data(), out.size());
#endif
  }
};

}  // namespace

const PosixCalls& real_posix_calls() {
  static constexpr PosixCalls calls = {
      .open = [](const char* path, int flags, mode_t mode) { return ::open(path, flags, mode); },
      .close = ::close,
      .pread = ::pread,
      .pwrite = ::pwrite,
#if defined(__APPLE__)
      .fcntl = [](int fd, int command) { return ::fcntl(fd, command); },
#else
      .fdatasync = ::fdatasync,
#endif
      .fsync = ::fsync,
      .rename = ::rename,
      .unlink = ::unlink,
      .readdir = ::readdir,
  };
  return calls;
}

std::unique_ptr<Fs> make_posix_fs(const PosixCalls& calls) { return std::make_unique<PosixFs>(calls); }

Env& real_env() {
  static PosixFs fs(real_posix_calls());
  static RealClock clock;
  static RealRandom random;
  static Env env{fs, clock, random};
  return env;
}

}  // namespace vw
