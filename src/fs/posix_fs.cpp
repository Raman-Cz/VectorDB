// The real disk, for macOS and Linux.
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <dirent.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

#if defined(__linux__)
#include <sys/random.h>
#else
#include <stdlib.h>
#endif

#include "fs/fs.h"

namespace vw {
namespace {

Status os_error(const std::string& what, int error) {
  Code code = Code::kIoError;
  if (error == ENOENT) code = Code::kNotFound;
  if (error == EEXIST) code = Code::kAlreadyExists;
  if (error == ENOSPC || error == EDQUOT) code = Code::kResourceExhausted;
  return {code, what + ": " + std::strerror(error)};
}

// A failed sync is never "disk full, try again later": the system may already have dropped the data
// (delayed allocation reports a full disk here). kIoError makes the engine stop.
Status sync_error(const std::string& what, int error) {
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
int sync_descriptor(int fd, SyncKind kind) {
#if defined(__APPLE__)
  static_cast<void>(kind);
  return retry([&] { return ::fcntl(fd, F_FULLFSYNC); });
#else
  if (kind == SyncKind::kData) return retry([&] { return ::fdatasync(fd); });
  return retry([&] { return ::fsync(fd); });
#endif
}

class Descriptor {
 public:
  explicit Descriptor(int fd) : fd_(fd) {}
  Descriptor(Descriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  Descriptor& operator=(Descriptor&&) = delete;
  Descriptor(const Descriptor&) = delete;
  Descriptor& operator=(const Descriptor&) = delete;
  ~Descriptor() { reset(); }
  int get() const { return fd_; }
  void reset() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

 private:
  int fd_;
};

class PosixFile final : public File {
 public:
  PosixFile(Descriptor fd, std::string path) : fd_(std::move(fd)), path_(std::move(path)) {}

  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
    size_t done = 0;
    while (done < out.size()) {
      const auto n = retry([&] {
        return ::pread(fd_.get(), out.data() + done, std::min(out.size() - done, kMaxPiece),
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
        return ::pwrite(fd_.get(), bytes.data() + done, std::min(bytes.size() - done, kMaxPiece),
                        static_cast<off_t>(offset + done));
      });
      if (n < 0) return os_error("write " + path_, errno);
      if (n == 0) return {Code::kIoError, "write " + path_ + ": no bytes were accepted"};
      done += static_cast<size_t>(n);
    }
    return {};
  }

  Status sync(SyncKind kind) override {
    if (sync_descriptor(fd_.get(), kind) == -1) return sync_error(path_, errno);
    return {};
  }

  Result<uint64_t> size() override {
    struct stat info {};
    if (::fstat(fd_.get(), &info) != 0) return os_error("size of " + path_, errno);
    return static_cast<uint64_t>(info.st_size);
  }

 private:
  static constexpr size_t kMaxPiece = size_t{1} << 30;  // macOS refuses calls above 2 GiB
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
  PosixLock(Descriptor fd, std::pair<dev_t, ino_t> key) : fd_(std::move(fd)), key_(key) {}
  ~PosixLock() override {
    LockTable& table = LockTable::instance();
    std::lock_guard guard(table.mutex);
    // Close first. If the entry went first, another thread could take the lock, and this close
    // would then drop it.
    fd_.reset();
    table.held.erase(key_);
  }

 private:
  Descriptor fd_;
  std::pair<dev_t, ino_t> key_;
};

class PosixFs final : public Fs {
 public:
  Result<std::unique_ptr<File>> create(const std::string& path) override {
    return open_file(path, O_RDWR | O_CREAT | O_EXCL, "create ");
  }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    return open_file(path, O_RDWR | O_CREAT | O_TRUNC, "create ");
  }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override {
    return open_file(path, O_RDONLY, "open ");
  }
  Status rename(const std::string& from, const std::string& to) override {
    if (::rename(from.c_str(), to.c_str()) != 0) return os_error("rename " + from, errno);
    return {};
  }
  Status remove(const std::string& path) override {
    if (::unlink(path.c_str()) != 0) return os_error("remove " + path, errno);
    return {};
  }

  Result<std::vector<std::string>> list(const std::string& folder) override {
    std::unique_ptr<DIR, int (*)(DIR*)> dir(::opendir(folder.c_str()), &::closedir);
    if (dir == nullptr) return os_error("list " + folder, errno);
    std::vector<std::string> names;
    while (true) {
      errno = 0;
      const dirent* entry = ::readdir(dir.get());
      if (entry == nullptr) break;
      const std::string name = entry->d_name;
      if (name != "." && name != "..") names.push_back(name);
    }
    if (errno != 0) return os_error("list " + folder, errno);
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

  Status sync_folder(const std::string& folder) override {
    const Descriptor fd(retry([&] { return ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); }));
    if (fd.get() < 0) return os_error("open folder " + folder, errno);
    if (sync_descriptor(fd.get(), SyncKind::kFull) == -1) return sync_error("folder " + folder, errno);
    return {};
  }

  Result<uint64_t> free_space(const std::string& folder) override {
    struct statvfs info {};
    if (::statvfs(folder.c_str(), &info) != 0) return os_error("free space of " + folder, errno);
    return static_cast<uint64_t>(info.f_bavail) * info.f_frsize;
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
    Descriptor fd(retry([&] { return ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600); }));
    if (fd.get() < 0) return os_error("open " + path, errno);
    struct flock range {};
    range.l_type = F_WRLCK;
    range.l_whence = SEEK_SET;
    if (retry([&] { return ::fcntl(fd.get(), F_SETLK, &range); }) == -1) {
      if (errno != EACCES && errno != EAGAIN) return os_error("lock " + path, errno);
      char owner[256] = {};
      static_cast<void>(retry([&] { return ::pread(fd.get(), owner, sizeof owner - 1, 0); }));
      return Status(Code::kLocked, folder + " is open in another process (" + owner + ")");
    }
    if (::ftruncate(fd.get(), 0) != 0) return os_error("write " + path, errno);
    if (retry([&] { return ::pwrite(fd.get(), note.data(), note.size(), 0); }) == -1) {
      return os_error("write " + path, errno);
    }
    struct stat info {};
    if (::fstat(fd.get(), &info) != 0) return os_error("open " + path, errno);
    const std::pair key{info.st_dev, info.st_ino};
    table.held[key] = ::getpid();
    return std::unique_ptr<FolderLock>(std::make_unique<PosixLock>(std::move(fd), key));
  }

 private:
  static Result<std::unique_ptr<File>> open_file(const std::string& path, int flags, const char* what) {
    Descriptor fd(retry([&] { return ::open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW, 0600); }));
    if (fd.get() < 0) return os_error(what + path, errno);
    return std::unique_ptr<File>(std::make_unique<PosixFile>(std::move(fd), path));
  }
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

Env& real_env() {
  static PosixFs fs;
  static RealClock clock;
  static RealRandom random;
  static Env env{fs, clock, random};
  return env;
}

}  // namespace vw
