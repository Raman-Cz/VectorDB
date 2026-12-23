/* Counts the calls that make data safe on the disk, inside of any program on macOS.
 *
 *   cc -dynamiclib -O2 bench/compare/sync_probe.c -o sync_probe.dylib
 *   SYNC_PROBE_OUT=counts.txt DYLD_INSERT_LIBRARIES=$PWD/sync_probe.dylib <program>
 *
 * The documents of a product say what is safe. This shows what the program really asks the system
 * for. The file gets one line for each call: its name. Only F_FULLFSYNC also empties the cache of
 * the drive on macOS (see `man fsync`). A program with a hardened signature ignores the library.
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define REPLACE(ours, theirs)                                                                   \
  __attribute__((used, section("__DATA,__interpose"))) static struct { const void *a, *b; }      \
      replace_##theirs = {(const void*)&ours, (const void*)&theirs}

static void note(const char* line) {
  static int file = -1;
  if (file < 0) {
    const char* path = getenv("SYNC_PROBE_OUT");
    if (path == NULL) return;
    file = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644); /* two threads may both open it: harmless */
  }
  (void)!write(file, line, strlen(line));
}

static int probe_fsync(int file) {
  note("fsync\n");
  return fsync(file);
}

static int probe_msync(void* start, size_t length, int flags) {
  note((flags & MS_SYNC) != 0 ? "msync(MS_SYNC)\n" : "msync(MS_ASYNC)\n");
  return msync(start, length, flags);
}

static int probe_fcntl(int file, int command, ...) {
  va_list arguments;
  va_start(arguments, command);
  void* argument = va_arg(arguments, void*);
  va_end(arguments);
  if (command == F_FULLFSYNC) note("F_FULLFSYNC\n");
  if (command == F_BARRIERFSYNC) note("F_BARRIERFSYNC\n");
  return fcntl(file, command, argument);
}

REPLACE(probe_fsync, fsync);
REPLACE(probe_msync, msync);
REPLACE(probe_fcntl, fcntl);
