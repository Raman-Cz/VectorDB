# Work on vecwell

You need a C++20 compiler, CMake 3.24 or later, Ninja and Python 3.9 or later. On a Mac, the checked builds also need `brew install llvm`,
because the memory checker of Apple's clang hangs on macOS 27.

## Build and test

```sh
tools/build.sh fast                 # optimized build, and all tests
tools/build.sh debug '^test_wal$'   # with the memory checker, and only the tests with this name
JOBS=2 tools/build.sh tsan          # with the race detector, and 2 compilers at once
```

| Preset | What it is for |
|---|---|
| `fast` | daily work, planted bugs, speed |
| `debug` | wrong memory access and undefined behaviour (AddressSanitizer, UBSan) |
| `tsan` | races between threads (ThreadSanitizer) |
| `release` | what users get, without test hooks |

The results are in `build/<preset>`. The last 60 lines of the test output are on the screen, and all of it is in `build/<preset>-test.log`.
A new file `tests/unit/<module>_<topic>_test.cpp` becomes part of the program `test_<module>` by itself.

## Planted bugs

A test that cannot fail is worth nothing. So the code holds known mistakes, for example `if (!VW_PLANT("wal.no_seal_group"))`.
Each one is off, and a release does not contain them. This command switches on one after the other, and at least one test must fail each time:

```sh
tools/planted_bugs.sh '^wal\.'      # all planted bugs of one module
VW_PLANT=wal.no_seal_group build/fast/tests/test_wal    # look at one of them
```

If you add a rule, add a planted bug that breaks it. If the script says `NOT NOTICED`, write a better test.

## The crash checker

It gives random requests to the engine and to a simple model, stops the simulated disk at some operation, opens the database again and compares.
`tools/build.sh fast` builds it.

```sh
build/fast/tests/crash_runner --seeds 1..50 --minutes 5 --jobs 2     # many random runs
build/fast/tests/crash_runner --seeds 1..50 --shape damage           # the files are also damaged
build/fast/tests/crash_runner --seed 7                               # repeat one run
```

A failed run prints the command that repeats it. At the end you see how often each case happened. `HOLE` means that a case never happened, so this run says nothing about it.

## Fuzzing

```sh
tools/fuzz.sh 1                     # one minute for each reader of files and requests
tools/fuzz.sh 10 '^graph$'          # ten minutes for one of them
```

An input that shows a fault is in `build/fuzz/found`. Add it as a normal test before you repair the fault.

## Rules

1. Read [docs/CODE_RULES.md](docs/CODE_RULES.md). `python3 tools/check_rules.py` checks a part of it and must say `0 problems`.
2. Write the test first, and see it fail. This holds for new rules and for repairs.
3. [docs/API.md](docs/API.md) is the contract. Change it before the code, and in the same pull request.
4. If you change what is in a file, follow section 12 of [docs/FORMAT.md](docs/FORMAT.md). The test `format` compares that document, the engine and `tools/read_format.py`.
5. Write short sentences, in documents, comments and commits. Say what you ran, what failed and what you did not test.
6. The author of `tests/model` does not read the engine, and the authors of the engine do not read `tests/model`. Two people who share a mistake cannot find it.
7. Add no library without a decision in [docs/DECISIONS.md](docs/DECISIONS.md), and add its license to [extern/NOTICES.md](extern/NOTICES.md).

If you found a security problem, read [SECURITY.md](SECURITY.md) first.
