# Reading guide: understand the engine in five walks

This guide is for the owner of the project, and for everybody who wants to judge the code instead of believing it.
AI agents wrote all of it. A reader who can explain a part owns that part. Until then, it is only a claim.

**Do not read everything.** `src` has about 20,000 lines. The five walks below touch about 5,000 of them, and they carry every promise of the README.
At a careful 400 lines per hour, one walk is one evening of 2 to 3 hours.

## How to walk

1. Read the question first. Write your guess on paper, in one sentence.
2. Open the files in the given order. Each file starts with a comment that says what it promises. Read the header before the `.cpp`.
3. Answer the question, with a file and a line.
4. Do the experiment. **Write down what you expect before you run it.**
5. Put a date into the table at the end only if you can explain the walk without the code.

**Planted bugs are your laboratory.** The engine holds more than 250 known mistakes that a test can switch on. In the code they look like this: `VW_PLANT("engine.answers_before_sync")`.
A test build runs one of them with `VW_PLANT=<name>` in front of the command. A release build does not contain them.

Build once: `JOBS=4 tools/build.sh fast`. After that, the test programs are in `build/fast/tests/`.

## Walk 1: one write, from the call to the answer

**Question:** at which line is a write safe from a power cut, and at which line does the caller hear about it?

| Step | File | Look at |
|---|---|---|
| 1 | `src/engine/types.h`, `database.h` | What a row is. What a caller can ask for |
| 2 | `src/engine/database.cpp` | `Database::put`: a wrong request is refused here, before the queue |
| 3 | `src/engine/jobs.cpp` | `Jobs::write` puts the call into a queue and waits. `run_committer` is the only thread that changes data |
| 4 | `src/engine/committer.cpp` | `commit`, `write_group`, `publish_view`. **The 45 lines of `write_group` are the heart of the engine** |
| 5 | `src/wal/writer.cpp` | `write_group` and `sync`. Why is `failed_` set before the call and not after it? |
| 6 | `src/engine/state.cpp` | `apply`: the only way to change rows. The recovery uses it too |

**The ideas:**
- *Write-ahead log:* the change goes into a log file first. After a crash, the log is read again.
- *Group commit:* one sync of the disk takes about 4 ms. So many callers share one sync.
- *Snapshot:* a reader gets a pointer to a state that never changes. Readers and the writer do not wait for each other.

**Experiment:** `VW_PLANT=engine.answers_before_sync build/fast/tests/test_engine`. Which kind of test notices it, and why can a normal test never notice it?

**Check yourself:** two clients write at the same time, and the sync fails. What does each of them hear? Why not "it did not work"?

## Walk 2: the power goes off, and the database opens again

**Question:** which file is believed first, and what decides where the log ends?

| Step | File | Look at |
|---|---|---|
| 1 | `docs/DESIGN.md` | Sections 5 to 7 |
| 2 | `src/store/manifest.cpp` | `publish_manifest`: write a new file, sync it, rename it, sync the folder. Which step can be left out? None. Say why for each |
| 3 | `src/engine/recovery.cpp` | `Opening::run`: 25 lines show the whole order |
| 4 | `src/wal/reader.cpp` | How the end of the log is told apart from damage in the middle |

**The ideas:**
- *Atomic replace:* a rename gives the old file or the new file, never a half one.
- *Torn write:* a power cut can store one half of a write. Checksums find it.
- *A failed sync is final:* after an error, the system may have thrown the data away. A second sync then says "ok" and lies.

**Experiment:** `VW_PLANT=engine.log_not_synced_before_publish`, and then `wal.goes_on_after_failed_sync`. For each: tell the story of the lost row, step by step.

**Check yourself:** somebody copies the folder while the database runs, and the copy misses the end of the log. Which rows are gone, and does the engine notice?

## Walk 3: one search

**Question:** when is the answer exact, and how does the caller know?

| Step | File | Look at |
|---|---|---|
| 1 | `src/engine/search.cpp` | One search is split into parts: each memtable and each segment, for words and for vectors |
| 2 | `src/engine/search_sides.cpp` | How the two lists become one (reciprocal rank fusion: a rank counts, not a score) |
| 3 | `src/index/scan.cpp` | Short codes find candidates, the full vectors decide. A bound proves that no better row was dropped |
| 4 | `src/index/graph_search.cpp`, `walk.h` | HNSW: go from neighbour to neighbour, always to the best one. It can miss rows |
| 5 | `src/text/search.cpp` | BM25: rare words count more, long texts count less |

**The ideas:** best-first search with a heap; an *approximate* index trades answers for time; *recall* is the part of the true answers that was found.

**Experiment:** open `vecwell serve <folder> --dashboard`, search with and without "Exact", and compare. Then measure the quality of a collection above 100,000 rows.

**Check yourself:** a filter keeps 0.1% of the rows. Why is the scan then better than the graph?

## Walk 4: a deleted row, until its bytes are gone

**Question:** after which step can nobody find the text of a deleted row in any file?

| Step | File | Look at |
|---|---|---|
| 1 | `src/engine/state.cpp` | A delete only sets a mark. The segment file never changes |
| 2 | `src/engine/flush.cpp`, `merge.cpp` | Rows move into new files, and marked rows stay behind |
| 3 | `src/engine/committer_jobs.cpp` | `begin_purge`, `next_purge_part`, `complete_purge`, `check_folder` |
| 4 | `src/engine/file_hold.h` | Why a file can live longer than its last entry in the manifest |

**The ideas:** log-structured storage (files are written once, and later merged); a reader keeps old files alive.

**Experiment:** put a row with the text `needle-4711`, flush, delete it, and look with `grep -rc needle-4711 <folder>` after each step: after the delete, after a flush, after a purge.

**Check yourself:** name two places outside of this folder where the bytes can still be.

## Walk 5: do the tests deserve trust?

**Question:** who checks the checker?

| Step | File | Look at |
|---|---|---|
| 1 | `src/fs/sim_fs.h` | A disk that forgets what was not synced |
| 2 | `tests/model/model.h`, `model.cpp` | A second database in 250 lines. It is slow and simple |
| 3 | `tests/model/judge.cpp` | What must be true after each step |
| 4 | `tools/planted_bugs.sh` | For each planted bug, one test must fail |
| 5 | `docs/reviews/code-engine.md`, section "The tests themselves" | 32 of 81 wrong changes that no test noticed at first |

**Experiment:** change one line in `src/engine/committer.cpp` in a way that you think is harmful. Run `test_engine` and one minute of `crash_runner`. Did somebody notice? If not, you have found a gap. That is a real contribution.

**Check yourself:** name one fault that this whole system can never find. (A hint: the simulated disk was written by the same people.)

## What the owner has reviewed

Nothing yet. A date here means: I can explain this walk without looking at the code.

| Walk | Date | The one thing that surprised me |
|---|---|---|
| 1 One write | | |
| 2 Open after a crash | | |
| 3 One search | | |
| 4 A delete | | |
| 5 The tests | | |

## What you can skip at first

`unicode_table.h` is generated. `salvage*.cpp`, `backup.cpp` and `check.cpp` are important, but nothing else depends on them.
`src/index/kernels.h` and `codes.cpp` are about speed. The filter code in `src/filter` is careful work without a new idea.
