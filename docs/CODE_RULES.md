# Code rules

These rules hold for every person and every agent that writes code here. The build checks the ones marked **(checked)**.

## Shape

1. **Size (checked):** a file has at most 500 lines, a function about 60. An exception needs one line that says why.
2. **Modules (checked):** each folder in `src/` is its own build target. It links only what the table in `DESIGN.md` section 2 allows.
3. **Names:** use the words in `DESIGN.md` section 1 and no others. Types are `CamelCase`, functions and variables are `snake_case`, members end with `_`.
4. **Comments:** each header starts with what the part promises and its `DESIGN.md` section. Other comments say why, not what.
5. **No leftovers:** no TODO, no unused code, no commented-out code.

## Safety

6. **Errors (checked):** core code returns `Status` or `Result<T>`. Both are `[[nodiscard]]`, so the compiler reports an ignored error. Core code throws nothing.
   Only the thread pool (`src/base/thread_pool.cpp`) passes on an exception, and `std::bad_alloc` is the only one we expect.
   `service` catches JSON exceptions. `capi` and `server` catch everything at the edge.
7. **Ownership:** no `new`, no `delete`, no raw pointer that owns memory. A snapshot keeps its files alive with a shared pointer.
8. **Reading bytes:** only the bounds-checked reader in `base` parses stored bytes. After a checksum passes, still check every offset, length, count and row number before use.
   `reinterpret_cast` is allowed in `base`, `fs` and the distance kernels only.
   A public function of a module checks the sizes of what it gets, once, at its start: vector lengths, bitmap sizes, row counts. A mismatch is `kInvalidArgument`.
   `VW_CHECK` is for rules that only our own mistake can break. It stops the process in every build. Never use it on input from a user or a file.
   **Work is limited too.** For data from a file or a client, the number of steps may grow at most like `n log n`. Clients choose ids and words, so a hash table with such keys uses `siphash` with a secret key, or the code sorts instead.
9. **Disk, clock, random numbers:** only through the interfaces in `src/fs`. No `std::ofstream`, no `rand`, no direct clock call elsewhere.
10. **Threads:** only `engine` and `server` start threads. `index` may use a thread pool that the caller passes in. Each mutex has a comment that names the data it protects.
11. **Integers:** sizes from files are 64-bit. Check for overflow before you multiply or add them.
12. **Warnings are errors (checked):** `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`.

## Tests

13. **Test first** for each rule in the design: write the test, see it fail, then write the code.
14. **A test must be able to fail.** For each important rule there is a planted bug (`VW_PLANT("name")`), and a test that fails when it is on. `tools/planted_bugs.sh` switches on each one and checks this.
15. **Test names say the behaviour:** `"a torn last group is dropped"`, not `"test_wal_3"`.
16. **Random tests print their seed.** One seed gives one run.
17. **Independence:** the author of the crash checker works from `DESIGN.md` and `API.md`, not from the engine code.
18. **A bug fix starts with a test that fails.** The commit message names the cause.

## Shared files

19. `src/base/*`, `src/fs/fs.h`, `docs/API.md` and `docs/FORMAT.md` have one owner: the lead. Other agents ask for a change and do not edit them.
20. **Evidence:** "done" and "fixed" come with the command and its output. Without output, write "not run".
