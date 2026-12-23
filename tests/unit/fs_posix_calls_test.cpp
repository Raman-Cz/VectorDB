// The real disk, seen from below: which system calls it makes, in which order, and what it does
// with their errors. A test table stands between the disk and the system. It passes each call on,
// writes it down, and can make a chosen call fail.
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>

#include "fs/posix_calls.h"
#include "test_util.h"

using namespace vw;
using vw::test::bytes_of;
using vw::test::must;

namespace {

using Calls = std::vector<std::string>;

struct Watch {
  Calls calls;
  std::vector<int> open_flags;
  int kept_by_children = 0;    // files without "close on exec"
  std::string failing;         // this call fails ...
  int error = 0;               // ... with this error ...
  int skip = 0;                // ... after so many calls that work ...
  int times = 0;               // ... and so often
  size_t piece = SIZE_MAX;     // a read or write moves at most so many bytes
  std::function<void()> at_close;
};
std::mutex mutex;  // protects `watch`
Watch watch;       // the table holds plain functions, so what they share is global

bool fails(const char* name) {
  std::lock_guard guard(mutex);
  watch.calls.emplace_back(name);
  if (watch.failing != name || watch.skip-- > 0 || watch.times-- <= 0) return false;
  errno = watch.error;
  return true;
}
size_t piece_of(size_t size) {
  std::lock_guard guard(mutex);
  return std::min(size, watch.piece);
}
void check_close_on_exec(int fd) {
  std::lock_guard guard(mutex);
  if ((::fcntl(fd, F_GETFD) & FD_CLOEXEC) == 0) ++watch.kept_by_children;
}

const PosixCalls& real = real_posix_calls();

int watched_open(const char* path, int flags, mode_t mode) {
  if (fails("open")) return -1;
  const int fd = real.open(path, flags, mode);
  if (fd < 0) return fd;
  check_close_on_exec(fd);
  std::lock_guard guard(mutex);
  watch.open_flags.push_back(flags);
  return fd;
}
int watched_close(int fd) {
  std::function<void()> at_close;
  {
    std::lock_guard guard(mutex);
    at_close = std::exchange(watch.at_close, nullptr);
  }
  if (at_close) at_close();
  const int result = real.close(fd);
  return fails("close") ? -1 : result;
}
dirent* watched_readdir(DIR* folder) {
  check_close_on_exec(::dirfd(folder));
  return fails("readdir") ? nullptr : real.readdir(folder);
}

constexpr PosixCalls kWatched = {
    .open = watched_open,
    .close = watched_close,
    .pread = [](int fd, void* out, size_t size, off_t at) { return fails("read") ? -1 : real.pread(fd, out, piece_of(size), at); },
    .pwrite = [](int fd, const void* from, size_t size, off_t at) {
      return fails("write") ? -1 : real.pwrite(fd, from, piece_of(size), at);
    },
    // The syncs do not reach the drive. It would cost 5 ms for each one and show nothing.
#if defined(__APPLE__)
    .fcntl = [](int, int command) { return fails(command == F_FULLFSYNC ? "full sync" : "other fcntl") ? -1 : 0; },
    .fsync = [](int) { return fails("weak sync") ? -1 : 0; },
#else
    .fdatasync = [](int) { return fails("data sync") ? -1 : 0; },
    .fsync = [](int) { return fails("full sync") ? -1 : 0; },
#endif
    .rename = [](const char* from, const char* to) { return fails("rename") ? -1 : real.rename(from, to); },
    .unlink = [](const char* path) { return fails("unlink") ? -1 : real.unlink(path); },
    .readdir = watched_readdir,
};
#if defined(__APPLE__)
const std::string kDataSync = "full sync";
#else
const std::string kDataSync = "data sync";
#endif

// A real disk behind the table, with its own folder and a clean record.
class WatchedDisk {
 public:
  WatchedDisk() { watch = {}; }
  ~WatchedDisk() { watch = {}; }
  Fs& fs() { return *fs_; }
  const std::string& folder() const { return folder_.path(); }
  std::string path(const std::string& name) const { return join_path(folder_.path(), name); }
  static Calls take_calls() { return std::exchange(watch.calls, {}); }
  static void fail(const std::string& call, int error, int times = 1, int skip = 0) {
    watch.failing = call;
    watch.error = error;
    watch.times = times;
    watch.skip = skip;
  }

 private:
  test::TempFolder folder_;
  std::unique_ptr<Fs> fs_ = make_posix_fs(kWatched);
};

// The exit code of `body` in a child process, or -1 if it did not end within 10 seconds.
int in_child(const std::function<int()>& body) {
  const pid_t child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    ::signal(SIGALRM, SIG_DFL);
    ::alarm(10);
    ::_exit(body());
  }
  int state = 0;
  REQUIRE(::waitpid(child, &state, 0) == child);
  return WIFEXITED(state) ? WEXITSTATUS(state) : -1;
}

}  // namespace

TEST_CASE("each sync of a file and of a folder is the strongest call, in the order of the program") {
  WatchedDisk disk;
  auto file = must(disk.fs().create(disk.path("a")));
  REQUIRE_OK(file->write_at(0, bytes_of("one")));
  REQUIRE_OK(file->sync(SyncKind::kData));
  REQUIRE_OK(file->write_at(3, bytes_of("two")));
  REQUIRE_OK(file->sync(SyncKind::kFull));
  file.reset();
  CHECK(WatchedDisk::take_calls() == Calls{"open", "write", kDataSync, "write", "full sync", "close"});
  REQUIRE_OK(disk.fs().rename(disk.path("a"), disk.path("b")));
  REQUIRE_OK(disk.fs().sync_folder(disk.folder()));
  REQUIRE_OK(disk.fs().remove(disk.path("b")));
  CHECK(WatchedDisk::take_calls() == Calls{"rename", "open", "full sync", "close", "unlink"});
}

TEST_CASE("a failed sync is an io_error for every cause, and no other sync call follows") {
  for (const int error : {EIO, ENOSPC, EDQUOT, ENOTSUP, EINVAL, ENOENT, EEXIST}) {
    CAPTURE(error);
    WatchedDisk disk;
    auto file = must(disk.fs().create(disk.path("a")));
    static_cast<void>(WatchedDisk::take_calls());
    WatchedDisk::fail(kDataSync, error);
    CHECK_CODE(file->sync(SyncKind::kData), Code::kIoError);
    CHECK(WatchedDisk::take_calls() == Calls{kDataSync});
    WatchedDisk::fail("full sync", error);
    CHECK_CODE(file->sync(SyncKind::kFull), Code::kIoError);
    CHECK(WatchedDisk::take_calls() == Calls{"full sync"});
    WatchedDisk::fail("full sync", error);
    CHECK_CODE(disk.fs().sync_folder(disk.folder()), Code::kIoError);
    CHECK(WatchedDisk::take_calls() == Calls{"open", "full sync", "close"});
  }
}

TEST_CASE("a full disk is resource_exhausted in every call but a sync, and other errors are not") {
  const std::vector<std::pair<int, Code>> errors = {
      {ENOSPC, Code::kResourceExhausted}, {EDQUOT, Code::kResourceExhausted}, {EIO, Code::kIoError}, {EROFS, Code::kIoError}};
  for (const auto& [error, code] : errors) {
    CAPTURE(error);
    WatchedDisk disk;
    auto file = must(disk.fs().create(disk.path("a")));
    WatchedDisk::fail("write", error);
    CHECK_CODE(file->write_at(0, bytes_of("x")), code);
    WatchedDisk::fail("read", error);
    Bytes out(1);
    CHECK_CODE(file->read_at(0, out).status(), code);
    WatchedDisk::fail("open", error);
    CHECK_CODE(disk.fs().create(disk.path("b")).status(), code);
    WatchedDisk::fail("open", error);
    CHECK_CODE(disk.fs().create_or_replace(disk.path("b")).status(), code);
    WatchedDisk::fail("open", error);
    CHECK_CODE(disk.fs().open_read(disk.path("a")).status(), code);
    WatchedDisk::fail("open", error);
    CHECK_CODE(disk.fs().lock(disk.folder(), "me").status(), code);
    WatchedDisk::fail("rename", error);
    CHECK_CODE(disk.fs().rename(disk.path("a"), disk.path("b")), code);
    WatchedDisk::fail("unlink", error);
    CHECK_CODE(disk.fs().remove(disk.path("a")), code);
    WatchedDisk::fail("unlink", error);
    CHECK_CODE(disk.fs().create_or_replace(disk.path("a")).status(), code);
    WatchedDisk::fail("readdir", error);
    CHECK_CODE(disk.fs().list(disk.folder()).status(), code);
    CHECK(must(disk.fs().list(disk.folder())) == std::vector<std::string>{"a"});  // nothing happened
  }
}

TEST_CASE("a signal in the middle of a call changes nothing") {
  WatchedDisk disk;
  WatchedDisk::fail("open", EINTR, 3);
  auto file = must(disk.fs().create(disk.path("a")));
  WatchedDisk::fail("write", EINTR, 3);
  REQUIRE_OK(file->write_at(0, bytes_of("hello")));
  WatchedDisk::fail("full sync", EINTR, 3);
  static_cast<void>(WatchedDisk::take_calls());
  REQUIRE_OK(file->sync(SyncKind::kFull));
  CHECK(WatchedDisk::take_calls() == Calls(4, "full sync"));
  WatchedDisk::fail("full sync", EINTR, 3);
  REQUIRE_OK(disk.fs().sync_folder(disk.folder()));
  WatchedDisk::fail("read", EINTR, 3);
  Bytes out(5);
  CHECK(must(file->read_at(0, out)) == 5);
  CHECK(out == bytes_of("hello"));
  // A second close could close a file that another thread has just opened.
  static_cast<void>(WatchedDisk::take_calls());
  WatchedDisk::fail("close", EINTR);
  file.reset();
  CHECK(WatchedDisk::take_calls() == Calls{"close"});
}

TEST_CASE("a read or write that the system does in pieces is completed") {
  WatchedDisk disk;
  watch.piece = 3;
  const Bytes text = bytes_of("ten bytes!");
  auto file = must(disk.fs().create(disk.path("a")));
  REQUIRE_OK(file->write_at(2, text));
  CHECK(must(file->size()) == 12);
  Bytes out(20);
  CHECK(must(file->read_at(2, out)) == 10);
  CHECK(Bytes(out.begin(), out.begin() + 10) == text);
  WatchedDisk::fail("write", ENOSPC, 1, 2);  // the first two pieces arrive, the third one does not
  CHECK_CODE(file->write_at(0, text), Code::kResourceExhausted);
  WatchedDisk::fail("read", EIO, 1, 2);
  CHECK_CODE(file->read_at(0, out).status(), Code::kIoError);
  watch.piece = 0;  // a system that accepts nothing must not keep us in a loop
  CHECK_CODE(file->write_at(0, text), Code::kIoError);
}

TEST_CASE("an error in the middle of a listing is an error, not a short list") {
  WatchedDisk disk;
  for (const char* name : {"a", "b", "c", "d"}) static_cast<void>(must(disk.fs().create(disk.path(name))));
  for (int skip = 0; skip <= 6; ++skip) {  // 4 files, "." and ".."; the last call would find the end
    CAPTURE(skip);
    WatchedDisk::fail("readdir", EIO, 1, skip);
    CHECK_CODE(disk.fs().list(disk.folder()).status(), Code::kIoError);
  }
  CHECK(must(disk.fs().list(disk.folder())).size() == 4);
}

TEST_CASE("no file goes to a program that the process starts") {
  WatchedDisk disk;
  static_cast<void>(must(disk.fs().create(disk.path("a"))));
  static_cast<void>(must(disk.fs().create_or_replace(disk.path("b"))));
  static_cast<void>(must(disk.fs().open_read(disk.path("a"))));
  REQUIRE_OK(disk.fs().sync_folder(disk.folder()));
  static_cast<void>(must(disk.fs().list(disk.folder())));
  static_cast<void>(must(disk.fs().lock(disk.folder(), "me")));
  CHECK(watch.open_flags.size() == 5);
  CHECK(watch.kept_by_children == 0);
}

TEST_CASE("create_or_replace removes the old file and never empties it in place") {
  WatchedDisk disk;
  {
    auto old = must(disk.fs().create(disk.path("MANIFEST")));
    REQUIRE_OK(old->write_at(0, bytes_of("live")));
  }
  // The state that a crash in a rename can leave: two names of one file. The mode is wrong too.
  REQUIRE(::link(disk.path("MANIFEST").c_str(), disk.path("MANIFEST.tmp").c_str()) == 0);
  REQUIRE(::chmod(disk.path("MANIFEST.tmp").c_str(), 0644) == 0);
  static_cast<void>(WatchedDisk::take_calls());
  watch.open_flags.clear();
  auto file = must(disk.fs().create_or_replace(disk.path("MANIFEST.tmp")));
  CHECK(WatchedDisk::take_calls() == Calls{"unlink", "open"});
  CHECK((watch.open_flags.at(0) & (O_CREAT | O_EXCL | O_TRUNC)) == (O_CREAT | O_EXCL));
  REQUIRE_OK(file->write_at(0, bytes_of("NEW")));
  Bytes out(9);
  CHECK(must(must(disk.fs().open_read(disk.path("MANIFEST")))->read_at(0, out)) == 4);
  CHECK(as_text(ByteSpan(out).first(4)) == "live");
  CHECK(must(file->size()) == 3);
  struct stat info {};
  REQUIRE(::stat(disk.path("MANIFEST.tmp").c_str(), &info) == 0);
  CHECK((info.st_mode & 0777) == 0600);
  CHECK(info.st_nlink == 1);
}

TEST_CASE("a lock that is given back can not take the next lock along") {
  // The system drops every lock on LOCK when any handle of the file is closed. Another thread
  // tries to take the lock exactly while the first owner closes its handle.
  WatchedDisk disk;
  auto first = must(disk.fs().lock(disk.folder(), "first"));
  std::unique_ptr<FolderLock> second;
  std::thread other;
  watch.at_close = [&] {
    other = std::thread([&] {
      auto result = disk.fs().lock(disk.folder(), "second");
      if (result.ok()) second = std::move(result).value();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  };
  first.reset();
  other.join();
  REQUIRE(second != nullptr);
  const auto lock_in_child = [&] { return in_child([&] { return disk.fs().lock(disk.folder(), "child").ok() ? 0 : 1; }); };
  CHECK(lock_in_child() == 1);
  second.reset();
  CHECK(lock_in_child() == 0);
}
