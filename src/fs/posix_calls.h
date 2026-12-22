// The system calls of the real disk, as a table that a test can watch and replace.
// Promise: production code uses the constant table real_posix_calls(), and nothing can change it
// while the program runs. The cost is one indirect jump for each system call.
// Everything that decides if data is safe goes through it: which sync call, in which order, and
// what an error becomes.
// Design: docs/DESIGN.md section 1 ("Sync"), docs/CODE_RULES.md rule 14.
#pragma once

#include <dirent.h>
#include <sys/types.h>

#include <memory>

#include "fs/fs.h"

namespace vw {

// Each entry has the meaning and the errors of the system call with its name.
struct PosixCalls {
  int (*open)(const char* path, int flags, mode_t mode);
  int (*close)(int fd);
  ssize_t (*pread)(int fd, void* out, size_t size, off_t offset);
  ssize_t (*pwrite)(int fd, const void* bytes, size_t size, off_t offset);
#if defined(__APPLE__)
  int (*fcntl)(int fd, int command);  // F_FULLFSYNC
#else
  int (*fdatasync)(int fd);
#endif
  int (*fsync)(int fd);  // too weak on macOS: it is in the table there so that a test can see it
  int (*rename)(const char* from, const char* to);
  int (*unlink)(const char* path);
  dirent* (*readdir)(DIR* folder);
};

const PosixCalls& real_posix_calls();

// A real disk that uses `calls`, which must live longer than the disk. Only tests need this;
// everybody else takes real_env().
std::unique_ptr<Fs> make_posix_fs(const PosixCalls& calls);

}  // namespace vw
